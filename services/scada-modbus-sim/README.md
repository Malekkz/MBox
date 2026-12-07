# scada-modbus-sim

The Modbus TCP simulator for tests (driver interface contract 14; decision
D-243): a thin executable over `libscada-modbus-sim`, where its usage, its
control commands and its tests are described
(`libs/scada-modbus-sim/README.md`). It is a test tool, not part of the
product image: only the install component `test-tools` holds it
(`cmake --install <build> --component test-tools --prefix <directory>`).

```
build/dev/services/scada-modbus-sim/scada-modbus-sim --help
```
