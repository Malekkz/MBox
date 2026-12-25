# scada-io

The local I/O process `io` (#107; driver interface contract 13). It scans
local inputs through the I/O HAL of `libscada-io` on one real-time scan
thread and writes their tags. After every cycle the scan thread wakes the
consumers of what it wrote with `scada_tag_notify_wake`, futex wakes only,
so a consumer of an io tag is woken within a scan period (DI 2.5, D-331).
With command sources in its configuration it takes requests (D-335): a
`READ_NOW` of an input is answered after the scan's next read. Outputs come
with a later slice of #107 (107-c2b); until then a configuration with an
output is refused at start.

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
refuses only what the compile refuses: a configuration with a local output
passes the check while the start still refuses it, until 107-c2b (D-358).

The scan runs every 10 ms. No option changes the period (D-312). Each
option is given at most once; a repeated one is refused.

Before it opens a line, `scada-io` records the configuration it serves in
the runtime directory (`--runtime-dir`, `/run/scada-io` by default) for its
stop step `scada-io-safe` (D-354). The directory must exist and be writable;
no line is opened while the record cannot be made.

For the simulator backend, set `SCADA_IO_SIM_STATE` to a state made by
`scada-io-sim` (D-307).

`scada-io` is not installed yet: it has no install rule until slice 107-e2
(D-305, the install gate).

Exit status:
- 0: stopped on request;
- 1: could not start (memory that ran out before the run included), or
  lost the database;
- 2: a malformed command line;
- 4: a stalled scan.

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
