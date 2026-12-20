# scada-io-sim

The control tool of the `scada-io` simulator (driver interface contract 14;
D-307). It is a thin executable over `libscada-io`, whose README and
`scada/io/sim_tool.h` describe it. It is a test tool, not part of the
product image: only the install component `test-tools` holds it
(`cmake --install <build> --component test-tools --prefix <directory>`).

```
scada-io-sim --state /tmp/io.state create --ring 256 board=relay1,relay2,0
scada-io-sim --state /tmp/io.state set board 0 1
scada-io-sim --state /tmp/io.state writes board relay2 refuse
scada-io-sim --state /tmp/io.state report board
scada-io-sim --help
```

`scada-io` and `scada-io-safe` find the state through
`SCADA_IO_SIM_STATE`, for simulator channels only. No installed unit sets
it.

Tests: `ctest --preset unit -R scada-io` and
`ctest --preset integration -R scada-io-sim` (see `libs/scada-io/README.md`).
