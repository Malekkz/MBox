# scada-drv-modbus

The Modbus driver process, `drv-modbus` (issue #105, decision D-257): a
thin executable that runs the Modbus protocol of `libscada-drv-modbus` in
the framework's Driver of `libscada-driver`. It runs the active version of
the version store and follows it (configuration schemas 13.5), attached to
the tag database of scada-tagd. It reads and writes over Modbus TCP
(D-257), Modbus RTU through a TCP gateway (`rtu_over_tcp`) and Modbus RTU
on a serial port (`rtu`; #106, D-288). For a serial port, the unit's user
needs the port's group: the install option `SCADA_SERIAL_GROUP`
(docs/install.md, "Serial ports of the drivers").

Its `main()` first puts its own thread under the normal scheduler
(SCHED_OTHER), whatever policy the process was started with, before any
thread exists; not in the check mode (`--check`), which inherits it from
scada-conf's validation. Where it may not leave SCHED_IDLE it runs on under
it and logs one WARNING, `driver-thread-policy-inherited` with THREAD `main` (D-360).

## Running it

```
scada-drv-modbus --store /var/lib/scada/conf
scada-drv-modbus --help
```

The installed unit `scada-drv-modbus.service` runs it as the user
`scada-drv-modbus`. Like every service, it is ordered after the store's
recovery only, not after scada-tagd: its attach waits for a generation by
itself (D-227). Its drop-ins in `scada-drv-modbus.service.d/`:

| Drop-in | Settings | Why |
| --- | --- | --- |
| `stop.conf` | `TimeoutStopSec=65s`, `KillMode=mixed` | a write in flight completes: the 60 s `write_timeout` cap and 5 s for the stop's margin (DI 10, D-257); a stop with no write in flight takes under 2 s |
| `memory.conf` | `MemoryMax=768M` | the 660 MiB memory gate and room; 537 MiB measured on the worst tree |

Its restarts are every service's, from the common unit template (reference
14.4, D-321): 5 s apart, and after five failed starts in 10 min it stays
failed while the rest runs, until `systemctl reset-failed scada-drv-modbus`.

**Shutdown time, for UPS hold-up sizing.** An orderly stop with no write
in flight takes under 2 s. A stop that arrives while a write is in flight
completes it first, each channel within its stop budget: 2 s, each unit's
longest list of several writes and the channel's longest single write,
each at most an order's lifetime of 60 s (D-286). A Modbus write is one
step, so a channel's budget is at most 62 s however many units are behind
it, and validation refuses any channel past 62 s (CF-645). An orderly
shutdown of the driver, its fail-safe writes included, therefore ends
within 65 s, the unit's `TimeoutStopSec`. Size the UPS hold-up time for the
driver's 65 s, or lower `write_timeout` where that is too long.

## How to test it

```
cmake --build --preset dev
ctest --preset dev -R 'scada-drv-modbus'
```

`scada-drv-modbus-process-integration-test` starts scada-tagd,
scada-modbus-sim and this executable on a store with a `tcp` and an
`rtu_over_tcp` channel. `scada-drv-modbus-link-test` checks that the
executable links no part of the configuration validator (D-185). The
`install-layout` test checks the unit and its drop-ins.
