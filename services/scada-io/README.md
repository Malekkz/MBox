# scada-io

The local I/O process `io` (#107; driver interface contract 13). It scans
local inputs through the I/O HAL of `libscada-io` on one real-time scan
thread and writes their tags. After every cycle the scan thread wakes the
consumers of what it wrote with `scada_tag_notify_wake`, futex wakes only,
so a consumer of an io tag is woken within a scan period (DI 2.5, D-331).
With command sources in its configuration it takes requests (D-335): a
`READ_NOW` of an input is answered after the scan's next read, and a command
to an output is written by the scan.

Outputs are served on the simulator and the `gpio` backend, on the scan
thread only (D-355, D-411):
- An output on an `iio` channel, or on a channel with `scan: helper`, is not
  served. The check mode refuses it (CF-671), so only a tree that was active
  before an upgrade has one. `scada-io` then does not run that channel: it is
  not opened, its points read as a disabled channel's, its output's lines are
  not driven (`driver-channel-not-run`, and `io-outputs-not-served` at ERROR),
  and every other channel runs (D-305).
- `scan: auto`, the default, is the safe choice for a `gpio` channel with
  outputs. On a memory-mapped chip it runs on the scan thread. On an I2C, SPI
  or USB chip its open is refused, with `io-outputs-not-served` at ERROR,
  before any line is touched.
- `scan: every_cycle` is taken as given (CW-660, CW-673). On a chip off the
  platform bus a hung bus stalls the scan: `scada-io` exits with status 4, and
  the stop step takes every local output to its `on_shutdown`. `scada-io`
  warns of it at the open, `io-outputs-bus-may-stall`.
- After an upgrade from a build that served no `gpio` output, `scada-io`
  drives the lines of the active tree at its first start. Check their
  `at_start`, `safe_state`, `on_shutdown` and `active_low` before it.

What becomes of an output's line (D-355, D-404):
- **At a stop** its `on_shutdown` is written before the lines are released.
- **After a crash** the kernel has released every `gpio` line, and its level
  is the board's until `scada-io-safe` writes the `on_shutdown`: a pull to the
  safe level belongs on the board (installation guide, section 7).
- **At a reload or a generation change** an output that stays is handed over:
  its line is neither moved nor released. One that is gone, or whose line
  changed, goes to its `on_shutdown` first. Past `generation_change_limit` an
  output goes to its safe state. If a new generation's file cannot be read
  within 500 ms, every output goes to its `on_shutdown`
  (`io-generation-unread`).
- **An output no longer served** whose `on_shutdown` is `hold` keeps its
  level with nothing in control of it: WARNING `io-output-uncontrolled`,
  also after a restart.

Its `main()` first puts its own thread under the normal scheduler
(SCHED_OTHER), whatever policy the process was started with, before any
thread exists; not in the check mode (`--check`), which inherits it from
scada-conf's validation. Where it may not leave SCHED_IDLE it runs on under
it and logs one WARNING, `driver-thread-policy-inherited` with THREAD `main` (D-360).

`main` only hands the command line to `scada::io::run_process`
(`libs/scada-io/include/scada/io/process.h`). With `--check` that function
runs the check mode and returns before anything else (D-358). Otherwise it:

1. locks the memory (D-312), and with the lock held, logs the WARNING
   `io-locked-pages-movable` if `vm.compact_unevictable_allowed` reads 1
   (DI 11.3; D-357; installation guide, section 7);
2. runs the framework's `Driver` over an `IoHal` in store mode;
3. destroys the HAL before the Driver detaches (D-305).

## Running

```
scada-io --store DIR [--base-dir DIR] [--retain-dir DIR] [--tagd-uid N]
         [--runtime-dir DIR]
scada-io --check
scada-io --help
```

`scada-io --check` is io's check mode, run by `scada-conf` at stage 7
(configuration schemas 13.1; D-358). It reads process io's expanded file
from descriptor 3, compiles it with the I/O HAL's compile and writes the
diagnostics in the line form on standard output. It opens no device, starts
no thread and writes no log. Exit 0: accepted; 1: refused, with at least one
error line; 2: not run (for one, `--check` with another argument). It
refuses an output that this build does not serve (CF-671), which the start
leaves out by the same rule. What it cannot know is the bus of a `gpio` chip.

The scan runs every 10 ms. No option changes the period (D-312). Each
option is given at most once; a repeated one is refused.

Before it opens a line, `scada-io` records the configuration it serves in
the runtime directory (`--runtime-dir`, `/run/scada-io` by default) for its
stop step `scada-io-safe` (D-354). The directory must exist and be writable;
no line is opened while the record cannot be made.

For the simulator backend, set `SCADA_IO_SIM_STATE` to a state made by
`scada-io-sim` (D-307).

Installed as `/usr/bin/scada-io` with its stop step and `scada-io.service`,
never without them (D-305, D-414); the unit and its drop-ins are described
in `docs/install.md`, "The local I/O process".

Exit status:
- 0: stopped on request;
- 1: could not start (memory that ran out before the run included), or
  lost the database;
- 2: a malformed command line;
- 4: a stalled scan;
- 5: the first configuration needs more file descriptors than the process
  may hold (`io-files-short`; D-415); the unit does not restart it.

## Testing

```
ctest --preset unit -R scada-io-unit-test
ctest --preset integration -R scada-driver-scan-integration-test
ctest --preset integration -R scada-driver-check-integration-test
```

The integration test's `IoProcess` and `IoCommands` cases run `scada-io`
against `scada-tagd` on the simulator. The check integration test runs
`scada-io --check` by `scada-conf`'s stage 7 runner, and traces it (not in
the sanitizer builds, D-203); `libs/scada-io/tests/check_mode_test.cpp`
runs the check mode in the unit test's process.

`IoCountedProcess` and `IoCountedCommands` run `scada-io-counted`, a test
build of `scada-io`, for conformance test 3's process row: no allocation
and no minor fault on the scan thread in 10,000 cycles (D-312). That bound
of 0 holds under `vm.compact_unevictable_allowed=0`. At 1, the kernel's
compaction can move a locked page, and a touch by the scan thread while
the page is being moved waits for the move and counts as a minor fault
(D-357). The bound stays 0 everywhere, and a failure names the
setting. With `SCADA_REQUIRE_NO_UNEVICTABLE_COMPACTION=1` when the build
is configured, as in the pipeline's integration shares, the tests fail at
once unless the setting reads 0.
