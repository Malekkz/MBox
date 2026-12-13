# scada-drv-modbus

The Modbus driver process, `drv-modbus` (issue #105, decision D-257): a
thin executable that runs the Modbus protocol of `libscada-drv-modbus` in
the framework's Driver of `libscada-driver`. It runs the active version of
the version store and follows it (configuration schemas 13.5), attached to
the tag database of scada-tagd. It reads and writes over Modbus TCP
(D-257). An `rtu` or `rtu_over_tcp` channel is logged and not run until
#106 (D-244).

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
| `restart.conf` | restarts 5 s apart, at most 5 failed starts in 10 min | reference 14.4 |
| `stop.conf` | `TimeoutStopSec=65s`, `KillMode=mixed` | a write in flight completes: the 60 s `write_timeout` cap and 5 s for the stop's margin (DI 10, D-257); a stop with no write in flight takes under 2 s |
| `memory.conf` | `MemoryMax=768M` | the 660 MiB memory gate and room; 537 MiB measured on the worst tree |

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
