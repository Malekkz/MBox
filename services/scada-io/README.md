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

`main` only hands the command line to `scada::io::run_process`
(`libs/scada-io/include/scada/io/process.h`). That function:

1. locks the memory (D-312);
2. runs the framework's `Driver` over an `IoHal` in store mode;
3. destroys the HAL before the Driver detaches (D-305).

## Running

```
scada-io --store DIR [--base-dir DIR] [--retain-dir DIR] [--tagd-uid N]
scada-io --help
```

The scan runs every 10 ms. No option changes the period (D-312). Each
option is given at most once; a repeated one is refused.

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
```

The integration test's `IoProcess` and `IoCommands` cases run `scada-io`
against `scada-tagd` on the simulator.
