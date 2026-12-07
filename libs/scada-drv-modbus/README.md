# libscada-drv-modbus

The Modbus protocol of the driver `scada-drv-modbus` (issue #105, P2-08),
built on `libscada-driver`. The behaviour is that of the driver interface
contract (`docs/contracts/driver-interface.md`, annex A) and the keys are
those of the configuration schemas contract (annex A).

The library is built in slices. This is the first:

| Part | Header | Contract |
| --- | --- | --- |
| The Modbus TCP frame of functions 1 to 4: encode, the test of the bytes received, the parse of an answer | `scada/drv_modbus/frame.h` | DI annex A, "Frame checks" (decision D-241) |

The code is written in-house; it uses no third-party Modbus library.

## How to test it

```
cmake --build --preset dev --target scada-drv-modbus-unit-test frame_fuzz
ctest --preset dev -R 'scada-drv-modbus|frame_fuzz'
```

`frame_fuzz` replays its seed corpus (`fuzz/corpus/frame_fuzz`) in every
build, and fuzzes in the `fuzz` build (`ctest --preset fuzz`).
