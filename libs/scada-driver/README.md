# libscada-driver

The driver framework that every protocol driver and `scada-io` are built on
(issue #104, P2-07). The behaviour is that of the driver interface contract,
`docs/contracts/driver-interface.md` (version 0.6); the configuration keys
are those of the configuration schemas contract (version 0.6).

The library is built in slices. These are the first two:

| Part | Header | Contract |
| --- | --- | --- |
| Raw values, as a protocol's decode delivers them | `scada/driver/raw_value.h` | 5.1, 5.2 |
| Compiled rules of a point's common keys, and their check | `scada/driver/point_rules.h` | 5.1 to 5.8; CS 4.7, 4.9, 5.3 to 5.5 |
| Processing after decode, staleness | `scada/driver/sample_processing.h` | 5.1 to 5.8, 7.5 |
| Device local time to UTC, from the unit's zone files | `scada/driver/zone_table.h` | 5.8; CS 4.6 (decision D-130) |
| Engineering value to raw value for a write; raw patterns | `scada/driver/write_conversion.h` | 8.4; CS 7.2 |
| The frame protocol interface and the capabilities | `scada/driver/protocol.h` | 2.2, 2.3, 2.8 |
| The HAL interface of local I/O, for `scada-io` (D-251) | `scada/driver/hal.h` | 13.5 |
| The SCHED_FIFO request of the scan thread, which never fails hard (D-252); the scan engine and thread themselves are internal (`src/scan_engine.h`, `src/scan_worker.h`) | `scada/driver/realtime_thread.h` | 2.5, 13.1 |
| The fail-safe state machine of local outputs: control lost, grace, repeats, precedence, journal (D-253); carried out by the scan cycle, its stop, generation limit and journal for the main thread (D-272), all internal | `src/fail_safe.h`, `src/scan_engine.h`, `src/scan_engine_fail_safe.cpp` | 8.13.2 to 8.13.4, 13.5 |
| What the fail-safe table and check 6 read of the tags for a local output: its mode, its controller, its panel (D-353), internal | `src/tag_host.h` | 8.2, 8.13.2 |
| The write budget of fail-safe writes, shared by the scan and command threads without a lock (D-272) | `src/fail_safe_budget.h` | 8.9, 8.13.4 |
| The open of local channels and their hand-over to the scan thread, and the orderly stop of local outputs and the end of a channel at a reload (D-353, D-355), internal (D-254) | `src/channel_opener.h`, `src/local_stop.h` | 13.4, 13.5 |
| The local outputs across a change: which ones end, the lines of those that stay, and the ones a restart left without a writer (D-355), internal | `src/channel_end.h`, `src/kept_lines.h`, `src/last_served.h` | 13.5 |
| Helper threads of local I/O: each channel placed on a helper (`Hal::placement`) gets one, started by the scan runner at its first open; the scan and the helper exchange requests and results through the channel's mailbox, one in flight, with no lock and no system call on the scan's side; a call in progress past its bound plus 1 s is a stall, applied once as a failed call and logged `io-helper-stalled`; at a stop or a channel end a helper is waited for per call, at most 11 s, and one given up on is logged `io-helper-stuck` and ends the process with the stall's status (D-359) | `src/helper_mailbox.h`, `src/helper_thread.h`, `src/scan_engine_helper.cpp` | 13.1, 13.5 |
| The stop step of local outputs as `scada-io-safe` runs it (D-274, D-354) | `scada/driver/stop_step_process.h`, `src/stop_step.h` | 13.4 |
| The record of the configuration `scada-io` serves, which its stop step reads (D-354), internal | `src/running_config.h` | 13.4 |
| The fail-safe journal to the log, internal (D-274) | `src/fail_safe_log.h` | 8.13.5, 13.4 |
| The run-time objects of an exchange: connection state, attempt, sample sink | `scada/driver/exchange.h` | 2.2, 3.1 |
| The compiled channel, device, point and poll group | `scada/driver/compiled.h` | 3.1, 6.1, 6.4, 6.5 |
| Block planning of reads | `scada/driver/plan.h` | 6.3, 6.5, 6.6, 5.5 |
| The order of service, pacing, keep-alive, retries, probes | `scada/driver/scheduler.h` | 6.2 to 6.6, 7.1, 7.4 |
| The deadlines of an exchange | `scada/driver/timing.h` | 7.1, 7.2 |
| Device states, demotion, probes' back-off, the run of time-outs | `scada/driver/failure.h` | 3.5, 7.3, 7.4 |
| What the engine needs of a connection and of time | `scada/driver/transport.h` | 7.1 to 7.3 |
| The exchanges of a channel worker: connect, retries, demotion, probes, closes, staleness | `scada/driver/channel_engine.h` | 6.2, 7.1 to 7.5 |
| The real connections: TCP, a serial port, the system clocks | `scada/driver/connections.h` | 7.1 to 7.3; CS A.1 (decision D-141) |
| The driver process: main thread, a worker per channel, the writes after attach, the channel watchdog, the bounded stop | `scada/driver/driver.h` | 2.3, 2.4, 2.6, 9.1, 10 (decision D-142) |
| The counts behind the system tags of the process, a channel and its devices | `scada/driver/diagnostics.h` | 11.1 (decision D-146) |
| Identity checks and restart rules: comparison, checks of the keys, the restart watch | `scada/driver/identity.h` | 3.6, 7.6; CS 4.8, 4.9 (decision D-147) |
| One round of a device's identity check, its verdict and text | `scada/driver/identity_run.h` | 3.6 (D-147) |
| The identity text of `sys.dev.<device>.identity` | `scada/driver/identity_text.h` | 3.6, 11.1 (D-147) |
| The text pattern of an identity check | `scada/driver/text_pattern.h` | CS 2.5 (D-147) |
| The engine's inputs of the check: deadline, full period, scheduler mode, identity points | `scada/driver/identity_setup.h` | 3.6, 7.6 (D-147) |

The worker writes the `sys.drv.<channel>.*` and `sys.dev.<device>.*` tags
of 11.1: states when they change, counters at most once a second, averages
rounded to 0.1 ms. At the stop it writes the counters' last values, then the
channel and its devices as not connected. The main thread writes the
`sys.proc.<process>.*` tags as the owner named like the process, and
`config_state` 0 again at the stop. A tag set must list them all (CS 12.5);
a driver whose tag set lacks one does not start. `identity` and
`identity_ok` exist only for a device with `identify`, and are written once
the check has a verdict. The device tags of slices not built yet
(`selections_lost`, `last_command_stage`) read NOT_INIT.

For local I/O the scan thread (owner `io.scan`) writes the same tags from
its own counts (DI 11.1, 0.36; D-344): states as they change, inside the
cycle, counters once a second, all channels in the same cycle. A failed HAL
call of an open channel makes its devices DEMOTED, and 10 OK reads in a row
make them RUNNING again; each change moves the device's epoch. The main
thread logs `io-device-demoted` and `io-device-recovered` at most once per
channel per heartbeat.

## Starting from the version store

A driver made without a configuration (`Driver(protocol, transports,
clock, settings, logger)` with `DriverSettings::store_dir`) loads it from
the version store (D-207, amending D-142):

- It tells the service manager READY=1 at once, with a status text, and
  feeds its watchdog while it waits. Running, the text is `running`, or
  `running; a reload is retrying` while a reload that failed for a reason
  that passes waits for its retry, and `running` again as soon as it
  applies (D-292, D-320). While a load keeps failing for a reason that
  passes, the text starts with `load failing since <UTC>; ` (D-320).
- It asks the tag library whether scada-tagd is down at most once a second
  on the main thread, and logs `driver-tagd-down` (WARNING) at once and
  every 10 min while it is, `driver-tagd-back` (NOTICE) when it is back;
  the status text starts with `scada-tagd down since <UTC>; ` meanwhile.
  A load at the start or after a reattach that ends while scada-tagd is
  down is held and applied once it is back, or replaced by a newer active
  version; a live reload is applied (D-327).
- It waits for the tag database (no base directory, no `current`, a
  generation not running, RETIRING) with a back-off of 1 to 10 s, and idles,
  trying again every 5 s, while the active version has no file of the
  process or the process is not in the generation's process table. It
  also idles while the store is missing or its open meets an I/O error or
  exhaustion: a WARNING `idle: the store cannot be opened: <code>` with
  the store (STORE) and the errno's text (REASON); it is not attached,
  writes no state and runs no channel (D-292, #437). A store present but
  unusable (a link loop, too long a path, not a directory, no permission)
  is attached to and refused: `config_state` 2 with `config_id` 0, CASE
  `store_unusable`, the store opened again every 5 s without a record
  until it can be used (D-320). A damaged active version is attached to
  and refused (`config_state` 2).
  Other attach errors end the process with exit 1.
- Once attached, one writer thread per owner writes 9.1 (BAD, NOT_INIT)
  at once; the loader thread loads the generation's file while the main
  thread keeps the heartbeat. One loader thread serves every load of the
  process, kept idle between loads, so that a compile is not given another
  malloc arena each time (D-263). A driver's unit runs it with one arena,
  `MALLOC_ARENA_MAX=1`, from the drop-in `scada-drv-.service.d/environment.conf`
  (a prefix drop-in: systemd 246 or newer, which older versions ignore
  without a message); started without its unit, as in most tests, it has
  the C library's default arenas. A generation that retires during the load or
  the start is left at once and the next one attached, never an exit; a
  load that ends after that, or no longer matches the header, is dropped
  and done again after the new attach.
- A checked load: each channel goes to its owner's writer, `config_id` and
  `config_state` 1 are written before any worker begins, then the workers
  and the command thread start, the start log follows, then
  `driver-running`. An output its protocol cannot write is a refused load. A refused load: `config_state` 2, the refused records,
  the tags left NOT_INIT, and `active` read again every 5 s.
- A load that fails in a way that passes (an I/O error, no memory or
  descriptor, a file that changed while read, a zone file not readable
  now) is not a refusal: it is retried with the back-off, `config_state`
  0 meanwhile, logged once per reason (`driver-load-retrying`); EACCES is
  a damaged version ("permissions"), and a missing file is tried once more
  before it is (D-213, D-292). While such failures go on, at the start or
  at a reload, the WARNING `driver-load-failing` (CONFIG_ID, REASON, COUNT,
  FIRST_TIME_US) is logged every 10 min, and `driver-load-failing-ended`
  (NOTICE, OUTCOME) once they end, if one was logged (D-320).
- Running, `active` is looked at when the store's directory reports a
  rename of it (an inotify watch, D-222) and every 5 s besides: a version
  of another hash sets `config_state` 3. Without the watch
  (driver-watch-unavailable, WARNING) the 5 s look alone serves.
- When the generation retires, the driver changes generation (DI 9.2,
  D-213): what is queued is answered ABORTED by the library, what was
  taken and not started ABORTED NOT_STARTED, a write in flight completes
  and is answered before the detach, selections end; the workers stop
  within the stop budget and the driver attaches to the new generation at
  once and loads it, the old
  configuration freed first (reused when the version is the same). Every
  order carries its generation's number; an outcome of another is counted
  in `stale_outcomes`, never answered. `driver-generation-changed` gives
  DURATION_MS, from the RETIRING to `config_state` 1. Past
  `generation_change_limit` the late change is logged at WARNING with the
  hold outputs left held: the safe write past the limit (G6) comes with
  phase 5. `scada-io` makes it for its local outputs, whose lines it holds
  meanwhile, with the old configuration (D-355).
- After every attach (at start and after each generation change) the
  driver logs once what the attach did with its retained values (TD 12,
  D-266): `driver-retained` with VALUES_RESTORED, FINAL_WAITS_EXPIRED,
  FILES_REJECTED, DIRECTORY_UNUSABLE, AGES_UNKNOWN and AMBIGUOUS_RESTORES,
  the counts of `scada_tag_retain_status`. It is at WARNING when
  FINAL_WAITS_EXPIRED, FILES_REJECTED, DIRECTORY_UNUSABLE or
  AMBIGUOUS_RESTORES is above 0, since values may then be older than the
  last ones written or missing, and at INFO otherwise. AMBIGUOUS_RESTORES
  counts values restored where the retain files held a tag differently and
  none was provably later than every other (TD 12, D-279). A restored value reads UNCERTAIN
  with RESTORED until the first poll of its point writes it again.
- A connection the change did not alter is kept across it (DI 9.2 step 8,
  D-226): same channel name, still enabled, the same reconnect row, and
  idle when its worker stopped (connected, no order sent and answered
  after the stop began, which is at the drain of DI 9.2 step 1 (#379),
  the last exchange's whole answer read: no read
  given up, no time-out). The new engine starts on it connected: its
  devices start again as after a connect, `sys.drv.<channel>.state` stays
  connected and `connects` and `refused_connects` do not move
  (driver-connection-kept, CHANNEL). Its transaction counter goes on, and
  whatever arrived on it meanwhile is dropped before the first send; with
  serial frames the first send also keeps the quiet time (D-229).
  Every other connection is closed in order (a FIN), at the stop or, if
  kept and not wanted, before any new connection opens. Kept connections are closed
  when the driver ends, its start fails, or it waits (idle, refused,
  retrying, or waiting for the tag database). The same holds for
  the enable fallback and the memory fallback below.

`scada-drv-test --store DIR --endpoint CHANNEL tcp HOST PORT ...` starts
the test protocol's driver this way.

The plan of a reload (DI 12, D-214) is here, the swap that carries it out
is not yet: `reload_plan(old, new)` matches channels, devices, points and
outputs by name and gives each the row of DI 12's table its change falls
under, from digests the compile step keeps per channel, device and output.
An added or removed object, or a changed tag, refuses the plan. A
protocol's own keys reset their device or reconnect their channel (a
phase-2 deviation).

The engine's side of the swap (D-216): an
engine built for the new configuration takes the old one's connection and
run-time objects by name (`ChannelEngine::take_over`), and its queued
orders end ABORTED NOT_STARTED when their output's row ends.

The command thread's side (D-217): a core built for
the new configuration takes the old one's orders in flight, selections,
rate references, write budgets and held results by name
(`CommandCore::take_over`). An order of an ended output that no worker
claimed is answered ABORTED NOT_STARTED; a selection of an ended output
ends with RELOAD; on the authority row, an AUTO selection the new entry
refuses ends (R-23). The thread holds requests from the offer
(`CommandThread::offer_reload`) until the workers took over
(`release_reload`).

The driver carries a reload live (D-218): when the store's active
version has the running hash and another `config_id`, it loads and
compiles the new version aside, builds both sides, holds the command
thread, hands each worker its new engine at a boundary, then releases the
command thread. `config_state` is 0 while it loads, 1 once applied, and 2
when refused (driver-reload-refused; the running configuration stays). A
failure that passes is not a refusal (D-292): a load that could not run
now, out of memory on the reload path, a loader that could not start, the
command thread refusing an overlapping reload, or a running file not held
because the store's open met an I/O error or ran out of memory or
descriptors, memory ran out, or its read failed with an I/O error (a
store denied, missing or not a directory is a refusal). The running
configuration stays, `config_state` stays 0, `driver-load-retrying` is
logged once per reason, and the reload is tried again after the back-off
(1 s to 10 s), or dropped (`driver-load-dropped` with VERSION) when
`active` moves first. A
thread that does not acknowledge in time is a stall (driver-reload-stalled,
exit 4); the restart loads the new configuration. driver-reload-loading
names what started it (`TRIGGER`: watch, poll or after-reload).

A reload that enables or disables a channel goes through the detach and
reattach of a generation change instead (D-222): the new configuration is
loaded and checked first, then the drain, the stop and the detach, and
the attach starts from it (driver-reload-fallback, then
driver-reload-applied with `FALLBACK=1`). As at a generation change,
selections end, what is queued or taken and not started is answered
ABORTED NOT_STARTED, a write in flight completes, and connections are kept
or reopened by the same rule (D-226).

A Driver made with a Hal (local I/O, `scada-io`) reloads through that
detach too (`REASON`: local channels reload through the detach unless the
file is identical), with one exception (D-324). When the new expanded file
equals the running one apart from its `config_id` and
`process_settings.scan_period`, the scan keeps running and no line moves.
The driver adopts the new `config_id` with `config_state` 1 and logs
driver-reload-applied. A new `scan_period` is taken at the scan's next cycle
boundary (D-323, D-328), logged as io-scan-retimed with `OLD_PERIOD_NS` and
`NEW_PERIOD_NS`. A start scans at its own file's period from the first cycle.
`DriverSettings::scan_period_ns` replaces the file's period, for tests only.

A reload whose two expanded files together reach 56 MiB
(`RELOAD_FALLBACK_BYTES`, the owner's (a), D-223) goes through the detach
and reattach too, with no load aside: the attach loads the new version.
Before any such detach the running version's expanded file is opened and
held; if the new configuration then fails (its load, compile or start),
the running configuration is loaded again from the held file and runs
again (driver-reload-recovered). A load, or a start, that failed for a
reason that passes (a start: out of memory) is not a refusal (D-292): the
new `config_id` keeps state 0 until the running configuration's start
writes its own with state 1, one NOTICE driver-reload-not-applied, and no
retry until `active` moves, since each retry would detach again. Any other
failure is a refusal (state 2, driver-reload-refused with `FALLBACK=1`). Only if that fails too is
the driver left refused, retrying from the store with the back-off
(driver-reload-recovery-failed), whether the second failure is a load or a
start: it never exits. The bound counts the file of the configuration
running now and is set from the worst tree shape measured; a generation
change during the detach ends the reload as a generation change. The held
file is released when the reload ends. driver-reload-applied carries
`LOAD_MS` and `BUILD_MS` (the load and the build aside); a look the
watch brings forward logs driver-store-look.

Not yet here: the safe write past the change limit.
`docs/decisions.md` D-130 to D-148 record the choices the contracts left
open.

## The check mode

`scada-conf` validates a tree with each protocol's driver executable in its
check mode (CS 13.1, D-211): `scada-drv-<protocol> --check`, the expanded
file read-only on descriptor 3. `run_check` (check.h) loads it with the
loader of the start, runs the same compile (`compile_file`: `configure`,
`plan` and the framework's checks, an unwritable output target included as
CF-641), and writes the diagnostics in the line form of 13.1. Exit 0:
accepted; 1: refused, at least one error line (the first error is always
written, its notes cut to what fits); 2: it could not run, the reason on
standard error, also when a diagnostic's code is one a check may not give:
outside CF-641 to CF-699 and not the warning CW-606, CW-608 or CW-609.
The compile gives the first two after the plans, per poll group, when
the channel's pacing or, on a serial line, the line time of one period's
requests exceeds the group's period (`pacing_warnings.h`, D-341), and
CW-609 per enabled device that no request can probe without reading a
`side_effect` or `exclusive` range (`probeable`, plan.h; D-366), CW-641
per enabled device with `keepalive` on whose plan has no keep-alive request
(DI 6.5, 17.1; D-383), and CW-642 once a unit whose longest write list
holds it, (n − 1) write intervals, longer than its shortest poll period,
`idle_timeout` or `keepalive` (`write_list_warnings.h`, D-385). They never
refuse a tree.
It attaches to nothing, starts no thread, opens no port, socket or device,
reads no standard input and writes no file. Its executable's `main()` first
makes it non-dumpable (`scada::forbid_core_dump()`), so that the CPU
limit's SIGXCPU starts no core dump helper, and exits with an error if it
cannot (D-418). Conformance test 22 traces its system calls and checks each
descriptor it opens, as root with the check itself as the check user
(`scada-driver-check-integration-test.CheckTrace`, `sudo ctest --preset
root`).

`scada-drv-test --check` is the test protocol's check mode.

## Logging

No thread that writes a heartbeat or a tag writes to the journal (11.3,
D-148). The main thread and each worker push records into a queue of their
own (`LogQueue` of libscada-common), which never blocks, allocates or makes
a system call; the logger's thread drains them at least every 20 ms. A
worker logs its devices' identity mismatches, matches and restarts, their
demotions and recoveries, absent points (once per connection) and write
echo mismatches (`driver-write-echo-mismatch`, WARNING: SENT, ECHO and
COUNT; D-285), and its
connection's losses, failed connects and own closes (with REASON; D-149),
through `LogLimit`:
the first of a kind and device at once, then one summary per 10 s with the
COUNT of the events since. A record a full queue refuses gives its count
to the next summary, so no count is lost; the refused records, and the
records the journal refused, are `sys.proc.<process>.log_dropped`. The
stop logs every held count, waiting for room in the queue 0.5 s at most,
drains every queue (1 s at most) and then writes `log_dropped` a last
time, before the run returns. The journal's order across threads is the
drain's, not the records' times. The main thread's queue holds 1024
records; a worker's, two per device of its channel and at least 64, unless
`DriverSettings::worker_log_queue` sets it (below 64 for tests only).

The REASON of `driver-connection-closed`, a close the driver made itself
(DI 7.3; D-149), and what it points to:

- `time-outs`: a run of time-outs over every live unit of the connection;
  devices silent or the link down. Also logged as a loss.
- `write time-out`: a write sent whole and not answered within its
  `write_timeout`; a device silent or slow on writes. The write is not
  sent again (#403).
- `partial frame`: a send cut off mid-frame, or a read's answer that
  stopped part-way; the link or the wiring.
- `broken answer`: an answer that is not one, a write's answer cut off
  part-way, or a write's echo that does not match; framing, a wrong unit or
  noise on the line.
- `side-effect read`: a read of a side-effect range that failed; it is not
  read again on that connection.
- `reconfigured`: a reload changed the channel's endpoint (DI 12).

The main thread writes `sys.proc.<process>.regions_refused`, the
`refused_now` of `scada_tag_map_status` (TD 2.2): the regions of other
processes it could not map at their latest look, read at every heartbeat
and written when it changes (D-271). Each sample that finds it higher than
the one before is a rise. The 1 s log pass that follows, in the same loop
turn, logs WARNING `regions refused` once for the rises since the last
record: MESSAGE_ID `driver-regions-refused`; NOW, the count at the latest
rise; RISES; COUNT, refused looks since the attach; the KIND, INDEX and
ERRNO of that rise's latest refusal; and its REGION, the region's file
name, and PROCESS, the process that writes it, from `scada_region_info`
(TD 2.7, D-291): an owner's regions by the owner's process, a queue by its
producer, a `proc` region by its process. So a rise and fall within one
second, 0 to 1 to 0, is still logged. A region that
stays refused is looked at again once a second and adds to COUNT, not to
the records.

`log_dropped` counts dropped records, not lost events: after a burst it can
be above zero while every COUNT still arrived. Compare the records' COUNTs
with `restarts` before concluding that events were lost. A mismatch record
refused in a burst comes back only as a count, without REASON, CHECK and
VALUE; the identity read stays in the device's `identity` tag. A queue
belongs to its first producer thread for life. With a slow sink the
Logger's destructor delivers the backlog after the run has ended, without a
bound; the journal sink does not block.

## Write requests

A device has outputs (`CompiledOutput`, filled by the compile step, and
until then by `scada-drv-test --output`), each naming its target point.
`check_request` runs checks 2 to 9 of contract 8.2 in order on a request
and its target: the target, the operation against the control model, the
value against the kind, the limits and the raw type, the source against the
output's mode tag `<output>.mode`, the local panel for AUTO, selections,
the device's state and the write limits (D-150). It sends and posts
nothing.

- Limits are compared exactly in the target's type; a NaN bound refuses
  every value.
- For AUTO and REMOTE, `limits.rate` refuses a step larger than the rate
  times the time since the last accepted value; for a first write, since a
  GOOD current value 1 s back, and with no GOOD value the request is
  refused. The operator's rate is `scada-cmd`'s.
- The local panel is in local when its input reads `local_panel.active`.
- The mode tag, the panel input and a first write's current value must be
  GOOD with no flag but LOCAL_TIME, which every owner's write without a
  device time carries (#197).
- Right after a generation change, a command can be refused at check 5
  (`NOT_AUTHORISED`, no reason) for up to about 1 s: the process that
  writes the mode tag is new to the driver in the new generation, and the
  driver reads the tag BAD with OWNER_DOWN until its library maps that
  process's region, at its look once a second (TD 11.2). A requester may
  repeat the command (#376).
- Write limits are kept in memory per point. An order reserves its write
  at check 9; the reservation is given back if nothing is sent, ends at the
  request's expiry, and is counted when the first byte is. A write that was
  sent is always counted. A restart starts a new count, so a driver in a
  crash loop may make `max_per_day` writes in each life (8.9). `max_per_day`
  is at most 100,000.
- A READ_NOW takes checks 2 and 8 only; check 2 also refuses a point a
  READ_NOW cannot read (D-183).

Selections (8.6, D-184) are the command thread's, one per output, made by
a SELECT with no device I/O (the gateway select). Its OPERATE (same
`select_request_id`, source, user and value) writes as a DIRECT would, and
ends it whatever its result; its CANCEL ends it. It also ends at its
`select_timeout` (`scada-drv-test --select-timeout-ms`, by default 30 s),
at a change of the output's mode tag or a read of it that is not GOOD, and
when its device's state changes. While it lives, a second SELECT is
ALREADY_SELECTED and a DIRECT SELECTED; a SELECT is BUSY while a write of
the output is pending, and RATE_LIMITED when the write limits would refuse
a write now (it reserves nothing). Each end nobody asked for is logged once
(`driver-selection-ended`, without the user), rate-limited.

For operators:
- A SELECT on a device that is not connected is REJECTED COMM_FAIL, and
  nothing is selected.
- After the device restarts or is demoted, its selections are over: an
  OPERATE answers NOT_SELECTED; select again. A quick reconnect keeps them.
- A SELECT whose OK could not be posted is not held: select again.

The command thread (D-151) runs when the configuration names sources
(`scada-drv-test --source S`). It takes each request from
`cmd.<protocol>.<S>`, checks it, and answers in `result.<protocol>.<S>`.

- A request that fails a check is answered at once.
- One that passes is an order to its channel's worker, at most
  `max_pending_writes` per channel; beyond that it is answered BUSY.
- The worker executes the order (D-180, D-181): it sends the output's list
  of writes in order, each once, with nothing to the unit in between,
  after checking that the device is RUNNING with the epoch check 8 read
  and that the request has not expired, and posts its result. A write that may
  still arrive closes a TCP connection before its result is posted; on a
  serial line the late bytes are discarded and the line's quiet time
  kept. A write's answer counts as a valid answer, and its time-out
  toward the device's demotion, as a read's do.
- A READ_NOW (8.14, D-183) reads its point once, at the head of the
  orders, by a planned request with no side effect, no exclusive range and
  outside every chain (or that request's split form); a point no such
  request reads, and a `wo` point, are NOT_SUPPORTED. It is answered OK
  when the device answered (the tag says what it read), TIMEOUT
  NO_RESPONSE when it did not, REJECTED BUSY when the device was busy,
  and is never retried; its wait ends at its expiry, and a send that
  failed is REJECTED COMM_FAIL with nothing sent. On a demoted device it
  is sent at once as a probe (time-out at most 1 s), at most one per
  physical unit in 10 s; a valid answer recovers the device, and a device
  with an identity check is checked before anything of it is published. A
  probe not answered leaves the unit's back-off and its next probe as they
  were. At most one READ_NOW of a point is queued.
  It counts toward demotion but not in the run of time-outs that closes a
  connection.
- After an OK, PARTIAL or TIMEOUT write of which something was sent, the
  output's feedback points on the channel (at most two) are read back once
  `settle` after the write's answer or deadline (8.10, D-183), by the
  request a READ_NOW would send. A read-back is a read: it obeys the
  request pacing, not the write interval, and runs only when no order
  waits or runs, one at a time: steady writes can postpone it, and an
  order waits behind at most one read-back. It has a table of its own, two
  entries per output, and is dropped at a lost or closed connection, at
  the stop and on a device that is not RUNNING with the same epoch; a
  newer write of the output replaces it. None is armed for a disabled
  feedback device. After a time-out that closed the connection the
  feedback waits for its group's next poll.
- A `wo` target's tag shows the value the device holds after an OK write,
  UNCERTAIN with LOCAL_TIME, its source time the time of the OK. It is
  never GOOD, and a `wo` point is never polled.
- From a write's first byte to its answer or deadline, the stop does not
  abandon it and a close of the connection is a reset (SO_LINGER 0). At
  the stop, an order not started is answered ABORTED NOT_STARTED and never
  sent; an order being executed completes, a list's later writes
  included, and its result is answered before the process detaches (DI
  10). Only an order whose outcome cannot be posted within the stop's
  budget (2 s) stays unanswered (9.3); the budget must cover the longest
  write deadline (#105).
- A write that was sent, whatever its result, may have executed: the rate's
  reference waits for its readback and is not reset. A readback is fresh
  when the target was updated after the write's last step was sent.
- A result its queue refuses as full is posted again until its request
  expires, then counted in `sys.proc.<process>.answers_dropped`.
- The rate's reference of an output is kept while one of its orders is in
  flight, and after an executed write until the target reads the value the
  device holds (the raw value sent, through the point's scaling): a
  readback that has not caught up is not a change from outside. Only a
  readback updated after the write's last step decides: its value confirms
  the reference, any other resets it. Without one, the wait ends after the
  target's `max_age`, or its poll period plus (retries + 1) time-outs; then
  any readback decides. A READ_NOW leaves it alone.
- At a stop, and after a stall, the command thread stops first. It posts
  the outcomes the workers posted already, then answers every order taken
  and not answered ABORTED NOT_STARTED, once. A request still in its queue
  is left there.

## Identity checks and restarts

A device with `identify` reads only its identity cycle after every connect,
recovery and restart, until its check has a verdict; nothing of it is
published before (3.6). A match makes it INITIALISING, then RUNNING on its
first answered poll. A mismatch with `refuse` makes it MISMATCH: its points
BAD without COMM_FAIL, re-checked every `backoff`, but no sooner than one
period of its identity points' group after the last check. With `warn` it
runs and `identity_ok` is false. A value it cannot read is a mismatch only
after max(`startup_grace`, 3 periods of that group); a busy answer is read
again up to `retries` times. A keep-alive of a device in its check proves
the link only: verdicts come from its identity cycles alone. A cycle that
nothing answered is read again a
period of the device's fastest group later, so a dead device is demoted as a
polled one is. Only a RUNNING device takes writes, fail-safe writes
included (`accepts_writes`; the owner's decision, D-147). The log has `driver-identity-mismatch` (REASON
`value`, `absent` or `unreadable`, CHECK, VALUE), `driver-identity-matched`
when a device leaves MISMATCH, `driver-device-restart`, and
`driver-write-echo-mismatch` (WARNING) when a write's answer echoes another
address, value or quantity than was sent (SENT and ECHO, each "address A
value V quantity Q"; the answer is otherwise a broken one; DI 0.20, D-285),
each with the COUNT since its last record: the first at once, then at most
one summary per 10 s per device, without the details (see Logging).

A restart rule that holds is a restart of the device's unit: every RUNNING
device of it is checked again, and its points written NOT_INIT (9.1). Every
rule sees the whole answer before any point of it is written, and an answer
that shows a restart writes no value. A device already being checked starts
its check again. The grace starts again once, until the unit has run the
longest group's period without a restart. When each rule is wrong:

| Rule | False restart | Missed restart |
| --- | --- | --- |
| `decreases` | A counter that wraps (one per wrap period: 18.2 h for a 16-bit counter of one count a second); a value the device lowers itself | A restart that leaves the value at or above the last one read, or that happens and recovers between two reads |
| `changes` | Any change the device makes in normal running | A restart that brings back the same value |
| `equals` | The flag set for another reason; it fires on the rising edge only, so a flag left set is one restart | A flag cleared again before the next read |

## What it does

- `compile_config` (`compile.h`, D-185) compiles the expanded file of the
  driver's process (configuration schemas 13.3) into the `CompiledConfig`
  the workers run. It reads the common keys of every channel, device,
  point and bit, each default from `scada/conf/defaults.h`; the protocol's
  `configure` reads its own binding; then each device is planned. A value
  it cannot take is refused at its file, line and column, as validation
  places it (CF-641 to CF-644, provisional). A device whose plan is
  refused is CF-641, or the protocol's `plan_refusal_code()` (650 to 699)
  when the refusal is OUT_OF_RANGE, points that cannot be read within the
  request limits (driver interface contract 2.2, D-384; Modbus CF-650).
  It is pure and allocates;
  nothing compiled points into the file. It compiles the framework keys,
  the bits, the point and device rules of 4.6 to 4.9 and 5.3 to 5.5 (scaling and the
  derived tag type, markers, counters, double points, enumerations,
  quality, health, identity, restart, device time) and checks each point
  with `validate_point_rules`. A health rule never applies to a health
  point, and its `applies_to` names and name patterns (CS 2.5) resolve
  as validation resolves them (D-204): the same matcher, each pattern once
  per device and against the names with its literal prefix, within
  validation's matching budget (past it, CF-641 with CF-113's text,
  D-211). At most 16 health rules apply to one point (CF-617): past that
  the device is refused before any rule is placed. Every point a rule names counts toward the 16, the
  write-only points and the health points included, as validation counts
  them, although a health point takes no rule. A rule without
  `applies_to` is refused, never read as `all`. Each device holds its
  health rules once, and each point a view of its own uses of them
  (`PointHealth`, 16 bytes; a use 4 bytes, 16 bits for the rule and 16
  for the companion's slot), so 16 rules on every point of
  the worst valid tree stay within the check mode's memory. A local device time takes its zone table from a
  `ZoneSource` the caller gives, so the compile reads no file.
  `device_time: { trust: synced }` is taken as configured: nothing checks
  that the device's clock is synchronized. Each output of the file is
  placed on its target point before the protocol's `configure`, which
  compiles its lists of writes; after it, its limits (in the target's
  type, `min` not above `max`), feedback (read back only when on one
  device of the same channel; a bit tag reads back the word that holds
  it) and area authority are compiled. An output whose kind lacks a list
  of writes it needs is refused at compile: a setpoint's value, a
  single's on, a double's or a step's on and off, a pulse's or a
  trigger's on. A single with an `on` list and no `off` list is on-only,
  and an on-only output with an `off` list is refused (CF-707). Each
  output's fail-safe data is the entry of the expanded file's fail-safe
  table that names it, with `refresh` and the orders its `safe_state`
  and `limits.release` send, computed as a request's; an action whose
  order cannot be sent is refused (CF-643).
- The loader (`load.h`, slice 8a-3a). `load_generation` loads a
  generation's configuration from the version store:
  - the version of the generation's `config_hash` (CS 13.5), opened once;
  - its `expanded/<process>.json` read through `read_expanded_file`,
    with the text freed before the compile;
  - `meta.json` and the file with the same `config_id` and the
    generation's hash;
  - the compile that frees the file before it plans, with the file's
    sources and the zone files of `zone_directory()` (the build's
    `SCADA_ZONEINFO_DIR`), read through the bounded reader.

  It ends LOADED, NO_MATCH, DAMAGED or REFUSED. `start_log` and
  `refused_records` give the start log's records (D-185, 8a-3a):
  `driver-config-loaded` (NOTICE), one `driver-output-held` per output
  whose commands check 3 refuses (WARNING; the driver refuses them, not the
  device): R-22's, and an output its protocol cannot write yet
  (`CompiledOutput::held`, RULE `protocol` and its REASON; DI 0.15,
  D-258), whose fail-safe actions are named as ones that cannot be carried
  out, `driver-control-loss-not-acted` (WARNING), and
  `driver-config-refused` with one `driver-config-refused-error` per
  compile error, up to 20 (ERROR). Every record fits the Logger's limits
  (`fits_logger`). A link or a directory where `active`'s expanded file
  should be is a damaged version, not a process without a channel. The
  driver's start uses it (see "Starting from the version store").
- Until phase 5 and 6 carry out refreshes and fail-safe actions (R-22,
  DI 8.13): an output whose `on_shutdown` or `on_generation_change` is
  not `hold`, or that has a `refresh`, refuses DIRECT, SELECT and
  OPERATE at check 3 with REJECTED `NOT_SUPPORTED`. CANCEL and READ_NOW
  are unaffected.
- An AUTO order is checked against its area's local panel twice: at
  admission (check 6) and again by the worker right before its first byte
  (check 11, R-21; D-233). Local control taken while it was queued ends
  it NOT_AUTHORISED `LOCAL_AUTHORITY` with nothing sent. A list is checked
  once, never between its steps.
- A `single` output without `on` and `off` encodings writes its state
  with the target's `invert` applied and in the target's raw width (CS
  4.7). An encoding is written as configured.
- Each named bit of a point (CS 5.4) has its own BOOL tag
  `<device>.<name>`, written with the point's value, its quality, flags
  and time, also when the point has `tag: false`.
- `process_sample` takes one raw sample of a point (an outcome, the raw
  pattern and number), the point's rules and run-time state, and the
  samples of its companions in the same poll with the quality their own
  processing gave them. It applies, in order: invalid markers on the
  pattern, non-finite values, the exponent, the scale, counters, double
  points, enumerations and bits, the quality and health rules (for every
  outcome), and the time of the sample. It fills a result the caller keeps
  (the point's tag and its bit tags). It allocates nothing, takes no lock
  and reads no clock (`SCADA_RT`).
- A protocol that converts text (not a view of its frame) writes it into
  the sink's decode text buffer (`SampleSink::text_buffer`, `text_used`;
  DI 2.2), one per channel, sized when the engine is built from the
  devices' decoded-text bounds above their frame; it is empty otherwise.
  Right after `decode`, each STRING sample's bytes must lie in the frame
  or the buffer's used part, else the sample is BAD with OUT_OF_RANGE
  (5.1). A chain of companions copies its held answers' text into the
  device's chain text room, so a held string keeps its own text (5.5,
  #302; D-255).
- An analog rule (`PointRules::analog`, D-412), which only a local
  protocol's `configure` sets, conditions a FLOAT64 value after the scale:
  clamped to `[min, max]` (UNCERTAIN with OUT_OF_RANGE while the sample is
  clamped), then a first-order backward-Euler filter whose state is the
  point's (`PointState::filter_*`), seeded by the first valid sample and
  again after a BAD one. The test HAL's `analog: true` point sets it from
  `filter_ms`, `clamp_min` and `clamp_max`.
- `check_stale` adds STALE once to a point that no read confirmed within
  its `max_age`, and turns a held value (`keep_last`, DEVICE_INVALID) BAD
  after `max_age`.
- `to_raw_value` converts a write's engineering value to the raw value, on
  the exact integer path or in binary64, and returns the engineering value
  the raw value reads back as; it refuses what does not convert exactly as
  the contract states. `raw_from_pattern` gives the raw value of a
  configured raw pattern (a safe state or a release value).
- `validate_point_rules` states what the compile step must refuse; rules
  that reach the processing anyway give BAD, never undefined behaviour.
- The library is compiled with floating-point contraction off
  (`-ffp-contract=off`, decision D-98), so scaled values have the same bits
  on x86-64 and ARM64.

- `plan_blocks` groups a device's points into the requests of each poll
  group within the read rules and the limits of each space, with a split
  form per request and a keep-alive request (D-135). A protocol whose points
  are spans of numbered units can use it as its `plan`.
- `Scheduler::take` chooses a channel worker's next request at a given
  monotonic time: the next step of an exclusive order first, then orders,
  then due poll groups (a chain of companions in progress first, then by
  priority and due time), then a keep-alive, within the pacing of each
  physical unit and of the channel (D-136). Only the channel worker calls
  it. It does no I/O and allocates nothing; the caller passes the time, so
  every test is deterministic. A channel the scheduler cannot run is
  refused once, when it is built (`Scheduler::status`).

## Known behaviour

- **A list of writes holds its unit.** A list (8.5) is an exclusive
  sequence: 5 writes at a 10 s write interval hold the unit and the devices
  that share it for 40 s, with no poll and no keep-alive (D-136).
- **Answering requests first; failing requests in a share (DI 6.2 step
  3, D-283).** Orders first, then a chain in progress, then the answering
  requests by priority and due time. A request whose failure 7.4 counted,
  after its retries, is failing: it is passed over in its cycle, so its
  device's other requests go on, and waits in a round robin, the oldest
  attempt first, that goes when nothing answering can be sent or once 4
  time-outs passed since the last failing attempt ended (at most a fifth
  of a busy line). Until each dead request has had its first counted
  failure it takes its turns like any due request: on the 250-unit line
  with 50 dead a live unit waited up to 65 s (103 s before D-283), and
  2.6 s once all were failing. The cost: the dead are demoted later (864 s,
  467 s before). An order to a failing target waits at the head of the
  round robin (DI 8.13.4). Figures: D-283 (`ctest --preset perf`). A
  device's state tag can show RUNNING for minutes after its points are
  COMM_FAIL: refuse a write on the points' COMM_FAIL, not on DEMOTED.
- **Probes use the windows between polls.** A probe goes when no request
  waits, its time-out ended before the next due poll if the window is at
  least 100 ms; one such probe per due time, and its time-out is no
  failure. Else, and after it, the probe waits up to 10 time-outs and then
  goes with its whole time-out (1 s at most) ahead of due polls, the oldest
  first, at most one such probe per channel in 11 probe time-outs: a
  returned unit is found also on a line where a request is always due, and
  once the dead are demoted a live unit waits at most its period and one
  probe time-out (2.03 s on the 250-unit line; D-138).
- **A probe never reads a side effect.** It is the plan's probe request,
  else the identity cycle, else one whole poll cycle if none of its
  requests reads a `side_effect` or `exclusive` range. A device with none of
  these (CW-609) is never probed: once demoted it is polled again only
  after a reconnect that follows a lost connection, or a restart (D-366).
- **Dead values go bad on time.** A poll's points are COMM_FAIL at the
  latest one period (or its retries' time-outs, if longer) after its first
  time-out, however long its retries wait for their turn (D-140).
- **A dead block of a live device rests.** A request that keeps failing
  while its device answers others is polled once per back-off (10 s,
  doubling to 300 s, by default); its points stay BAD. A request of a chain
  of companions never rests: a dead part of a chain is attempted every
  period (D-140).
- **A line that is never quiet is jammed.** When quiet times keep finding
  bytes for 5 s, a serial line counts a jam (`jams`) and sends anyway: no
  request for at most 5 s plus one quiet time (D-140).
- **A device with no probe request is probed by a poll cycle.** When every
  read of a device has side effects or is chained, its probe is one whole
  poll cycle at each back-off instant, and its samples are published as a
  poll's: a side-effect read is made once per back-off (D-138).
- **The connect blocks the worker.** `step` waits in the transport's
  connect up to `connect_timeout` (3 s by default); orders that arrive
  meanwhile wait as long. The command slices make the connect polled
  (D-140).
- **Orders can starve a chain.** On a busy unit, orders may keep dropping a
  chain of companions, which then never completes; there is no cap, and the
  poll group's achieved period shows it (D-136, R7).

- **Counter wraps.** A decrease from at least `limit`/2 to below it is a
  wrap (contract 5.4): it is written GOOD with no flag, whatever
  `on_decrease` says. A 32-bit counter that steps back from 3,000,000,000 to
  2,000,000,000 is therefore read as a wrap. A 64-bit counter never comes
  near half its limit.
- **Setpoints are rounded to the raw step.** On the binary64 path with an
  integer raw type, 12.34 on `divide_by: 10` is written as raw 123, which
  reads 12.3; `to_raw_value` returns 12.3 as the value written.
- **A late poll group does not catch up.** When a cycle ends after the next
  one was due, the next starts at once, and missed cycles are not sent.
- **SUBSTITUTED comes only from a configured substitute** (D-145): the
  `substitute` action writes its value UNCERTAIN with SUBSTITUTED, and every
  write that keeps that value, across a restart too, keeps the flag. A
  companion does not pass it on. A value forced at the device is not marked
  yet: no protocol carries a value with a mark (#136). `scada-drv-test
  --substitute RAW VALUE` gives a point that substitute, for the process
  test (#154).
- **No integer tag on a floating raw type** (CF-504, D-134), other than an
  enumeration or a double point: the rules are refused, a read is BAD with
  OUT_OF_RANGE and a write is refused. Use `value_type: float64`.

## Zone files

Device local times are converted with the unit's compiled zone files
(TZif) in the directory the CMake option `SCADA_ZONEINFO_DIR` sets (default
`/usr/share/zoneinfo`, an absolute path). A target image must carry them
there. They are read when a configuration is loaded. The driver and its
check mode read this directory only, never `TZDIR`, so that the check and
the run read the same files (D-185, 8a-3a). To run against another zone
database in development, configure a build with `-DSCADA_ZONEINFO_DIR=...`.
`ZoneTable::build`, which the driver's load does not use, still honours
`TZDIR` first.

- A zone name is an IANA name; `localtime`, `posixrules` and names under
  `posix/` or `right/` are refused.
- The file is opened beneath the directory (`openat2` with
  `RESOLVE_BENEATH`, Linux 5.6 and later). A link inside the directory, as
  zone aliases are installed, is followed; a link that leads out of it, or
  an absolute link, is refused. Where the kernel has no `openat2` (ENOSYS)
  the path is resolved and checked in user space (D-130).
- With `RESOLVE_BENEATH` the kernel fails a lookup through `..` when any
  rename runs during it (EAGAIN). The open is tried up to 8 times; if every
  try is interrupted the zone fails with UNAVAILABLE, not as unreadable
  (#216, D-173).
- Deployment requirement: a service sandbox (a seccomp filter, a container
  profile) must allow `openat2`. A filter that answers EPERM is a refusal
  and is not taken as a missing call, so the zone file is not read and a
  configuration with a local-time device is refused.
- A file without a footer rule makes every time after its last transition
  uncertain.
- A file in which more than 16 begins of intervals of constant offset
  (the table's start and each change) lie within less than the span of its
  offsets (the largest minus the smallest, with 0) of one another is
  refused as not valid, so that every conversion looks at a bounded number
  of intervals: at most 33 (#158, D-144).
  No real zone file comes near it: in each of the 499 zone files of the
  build machine, changes are further apart than the span of the offsets.

## Testing

`conformance.md` lists, for each conformance test of driver interface
section 15, the tests that run it and what is still missing (D-231). The
unit test `scada-driver-conformance-index` checks it against section 15
and the sources (D-236): `ctest --preset unit -R conformance-index`.
Its checker, `tests/conformance_index_check.cmake`, also checks each
protocol driver's index (`libs/scada-drv-modbus/conformance.md`).
`scada-driver-conformance-index-check` tests the checker itself on small
indexes, value-parameterised names among them (#387).

```
cmake --build --preset dev --target scada-driver-unit-test \
  scada-driver-engine-property-test scada-driver-plan-property-test \
  scada-driver-zones-test scada-driver-transport-test scada-driver-test-sim scada-drv-test \
  scada-driver-process-integration-test scada-tagd
ctest --preset unit -R 'scada-driver|sample_processing|tzif'
ctest --preset integration -R 'scada-driver-(zones|transport|process)'
```

To run a driver of the test protocol by hand against the simulator and a
running scada-tagd (its tag set must have the process `drv-test` and the
tags `<device>.<point>` of type INT64):

```
scada-driver-test-sim --tcp --map 1 0 0 3 --set 1 0 0 1234   # prints "tcp <port>"
scada-drv-test --base-dir <dir> --tagd-uid <uid> \
  --channel line1 tcp 127.0.0.1 <port> --device d1 1 --point v 0 1
scada-drv-test --help
```

`scada-drv-test` stops on SIGTERM or SIGINT with status 0 within the stop
budget (a read in flight is given up; a write sent, and the rest of its
list, completes): 2 s plus, per channel, the longest write list of each
unit summed, each list's whole wait, logged as
`STOP_BUDGET_MS` in `driver-running` (D-181). It ends with 4 on a stall (2.6)
or a worker that did not stop within the budget, 1 when it cannot start or,
started with `--config`, the generation retires (the reason on standard
error; with `--store` it changes generation, D-213), 2 on a bad command
line, 3 when a protocol call ran on the wrong thread. SIGHUP is ignored
(no signal reloads, ruling O-13); every other signal has its default.

- `scada-driver-compile-memory-perf-test` (`ctest --preset perf`, release
  flags only; one CTest test per gate,
  `scada-driver-compile-memory-perf-test.<Suite.Test>`, and `.others` for
  the quick cases, #426) loads and compiles the worst valid tree, the most coil
  points (444,437) the 4,000,000 nodes of CF-113 allow, their names padded
  to a 64 MiB file, in a child under RLIMIT_DATA 512 MiB, and fails above a
  peak of 480 MiB (D-185). The compile frees the file before
  it plans (`compile_config` with a `std::unique_ptr`). Its
  `GenerationChangeMemory.*` runs `scada-drv-test-counted`, scada-drv-test
  with a counting operator new, and expects no allocation of 64 KiB or
  more over the start, the change, a damaged version and its fix: the
  large containers of load, compile and engine build are `LargeVector`s,
  mappings of their own, so a generation change's resident peak does not
  depend on where small heap blocks fall (D-240). One run pins a small
  block at each attach (`--pin-small-block-at-attach`, test-only).
  `scada-drv-modbus-memory-perf-test.<gate>` runs twelve of the gates
  against scada-drv-modbus (`SCADA_MEMORY_DRIVER_PROCESS=drv-modbus`,
  each channel given a `host` and a port the test holds), at the same
  limits; its one-arena gate makes 15 changes and allows 128 KiB of growth
  after the first in all (D-268). Against scada-drv-test the one-arena
  gate makes 9 changes and measures the bytes in use (`uordblks`, from
  the test-only counted driver on SIGUSR2): changes 3 to 9 at most
  32 KiB above change 2, VmPeak at most 128 KiB above change 1 (D-261,
  "#400"). Under the drivers' deployed allocator
  environment the converting tree (30 changes) and the worst tree
  (20 changes, `scada-drv-test-memory-settle-perf-test` and
  `scada-drv-modbus-memory-settle-perf-test`, perf share 1) must settle:
  the last changes add nothing over the earlier ones (D-282, #485). The
  gates hold the retained memory, VmSize − `arena` + `uordblks` from the
  heap probe of either counted driver, within 16 KiB, and the heap's
  `arena` within 192 KiB; VmPeak is printed, not held, as it moves with
  where blocks land on the heap. `TheHeapProbeAnswersEverySignalDuringAChange`
  signals the probe about every millisecond through a change. A leak
  too small for these gates (about 1.6 KiB a change or less) is left to
  the 7-day soak of phase 10 ("no leaks", reference 18.2).
- The golden vectors are in `tests/golden/driver-vectors.txt`, a data file
  that the protocols and their simulators share (its header gives the
  format); `tests/golden_vectors_test.cpp` runs them. They compare value
  bits, so a difference between the architectures fails them.
- `scada-driver-zones-test` compares every zone of the build machine's
  database with the C library's reading of the same files, by a full search
  around every change from 1970 to 2100 (about a million local times, some
  15 s).
- The unit tests of local times need the zones `Europe/Berlin`,
  `America/Vancouver`, `America/New_York`, `Australia/Sydney`,
  `Australia/Lord_Howe`, `Europe/Dublin` and `Etc/GMT-3`; a machine without
  them fails the tests, it does not skip them.
- Fuzz targets: `sample_processing_fuzz` (samples, rule fields, a local
  zone, the write conversion; every accepted write is read back through the
  processing and must give the value written; a write carries SUBSTITUTED
  exactly when its value is a substitute) and `tzif_fuzz` (the zone file
  reader and the TZ string parser; transitions ordered, offsets within
  RFC 9636's bounds, an instant converts back to itself).
  `fuzz/sample_processing_seeds.py` writes the seeds of the paths
  `sample_processing_fuzz` must reach. `SCADA_FUZZ_STATS=1` makes a run
  print its writes by quality and the paths it hit. The test
  `sample_processing_fuzz-reach` replays the corpus with
  `SCADA_FUZZ_REACH=1` and fails unless it gives GOOD and UNCERTAIN writes,
  substitutes, holds and a good value after each (#165).
- `zone_file_test.cpp` builds a zone directory in the temporary directory,
  with links inside and out of it, a FIFO and a subdirectory, and reads it
  with `openat2` and with the fallback.
- The conformance tests of scheduling (9 to 14, the parts that need no
  failure handling) run the test protocol (`tests/test_protocol.h`, a
  scripted frame protocol with invented frames) over an in-process loopback
  (`tests/loopback.h`): simulated devices that answer its frames and log
  every request with its time, and a loop that drives the scheduler on an
  injected clock. Nothing sleeps; each exchange takes 1 ms of simulated
  time. `plan_test.cpp` checks the planner against plans worked out by
  hand, and `plan_property_test.cpp` checks every rule on 10,000 random
  plans from a fixed seed. It and `engine_random_test.cpp` (the channel
  engine's invariants for many seeds) are executables of their own, with
  their own time limits (`scada-driver-plan-property-test`,
  `scada-driver-engine-property-test`, #164).
- The conformance tests of failure handling (15, 16, 17, the dead-device
  part of 12 and the gateway and busy parts of 19) run the channel engine
  over a simulated transport (`tests/sim_transport.h`) on the same bus:
  answers arrive after a fixed latency on an injected clock, and a unit can
  be silent, busy, unreachable behind its gateway or answer garbage;
  connects can be refused and the peer can close. `failure_test.cpp` and
  `timing_test.cpp` check the accounting and the deadlines alone.
- `scada-driver-transport-test` (integration) runs the real transports
  across the boundary. A channel engine reads a device through
  `scada-driver-test-sim`, the test protocol's simulator in its own process
  (`tests/test_sim_main.cpp`; contract 14), over a TCP socket on 127.0.0.1
  and over a pseudo-terminal pair; the simulator reports every request and
  answer with its monotonic time, so the test checks the silence before
  each serial request. The rest runs against peers the test holds: a
  refused and a closed connection, a connect that times out, a send after
  a reset, a partial send, the abortive close, an interrupted wait, the
  socket options, a port opened twice, a rate and a parity the port does
  not take, an inherited mark or space parity, bytes queued before the
  connect, paths that are not ports. The self-connection check, the receive
  loop and the discard limit are unit tests (`connections_test.cpp`). A pseudo-terminal has no bit rate or
  parity (7.2): line timing is tested on the target board (#41). Every wait
  is on a condition with a time-out; nothing sleeps.
- `scada-driver-process-integration-test` (in `tests/integration`; one
  CTest test per suite, `scada-driver-process-integration-test.<suite>`,
  and `.others` for any suite not listed) runs
  scada-tagd, the simulator and `scada-drv-test` as processes, with a
  listener standing in for the service manager, and reads the tags through
  the C interface (`driver_fixture.h`). `driver_integration_test.cpp`: the
  writes after attach (9.1) before READY, a restored tag, a disabled
  channel, a kill and a restart, the owners of the tags, one notify per
  change, every protocol call on its thread (test 1), a lost and a refused
  connection (test 16), STALE (test 17). `driver_identity_integration_test.cpp`:
  a match, a mismatch with `refuse` and `warn`, a hot swap, a restart (the
  simulator's `--set-after`) and two whose COUNTs add up, with their tags
  and log records (D-147).
  `driver_stop_integration_test.cpp`:
  READY, WATCHDOG and STOPPING, a wrong notify socket, the signals, a stop
  with a read in flight, an idle worker, a peer's close, a stop and a
  retiring generation with a hung worker, a stall, a stall that logs the
  restart records it held, a spinning worker, a
  pause of the whole process, and the start's exit statuses (test 2). It
  takes about 2 minutes; the idle case alone runs 20 s.
  `driver_command_integration_test.cpp`, suite `KilledWithRequests`
  (test 28, tag database conformance test 17 with a driver; D-230): the
  driver is killed with a write sent and unanswered, two more taken and not
  sent, and one left in its queue; or with a list cut after its first step.
  Started again, it sends none of the taken requests and answers none, the
  library answers the one left in the queue ABORTED, and only a new request
  is executed. The simulator's write count shows each.
