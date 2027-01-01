# scada-io-safe

The stop step of `scada-io` (driver interface contract 13.4; D-274,
D-354): the service manager runs it after every stop of `scada-io`, as the
same user. It writes the `on_shutdown` value of each local output of the
configuration `scada-io` last served, then releases the lines, within 5 s.
It tries again a channel whose lines another process still holds, but not
one whose open its backend refused for good (DI 13.4, 13.5 `REFUSED`;
D-416): that channel fails the step at once, with `io-safe-channel`
STATE `refused` and an `io-safe-write-failed` for each output, and is
counted in CHANNELS_REFUSED of `io-safe-done`.
It is a thin executable over `libscada-io` and `libscada-driver`, installed
as `/usr/lib/scada/scada-io-safe` with `scada-io` and its unit, whose
`ExecStopPost=` it is (D-305, D-414; `docs/install.md`).

```
scada-io-safe --store /var/lib/scada/conf --runtime-dir /run/scada-io
scada-io-safe --help
```

Exit status: 0 done, or `scada-io` has no channel; 1 no configuration could
be loaded, or an output could not be written; 2 a malformed command line.

Tests: `ctest --preset unit -R scada-driver-unit` and
`ctest --preset integration -R scada-driver-scan`.
