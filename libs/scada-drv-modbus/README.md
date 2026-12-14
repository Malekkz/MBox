# libscada-drv-modbus

The Modbus protocol of the driver `scada-drv-modbus` (issue #105, P2-08),
built on `libscada-driver`. The behaviour is that of the driver interface
contract (`docs/contracts/driver-interface.md`, annex A) and the keys are
those of the configuration schemas contract (annex A).

The library is built in slices. These are the first two:

| Part | Header | Contract |
| --- | --- | --- |
| The Modbus TCP frame of functions 1 to 4: encode, the test of the bytes received, the parse of an answer | `scada/drv_modbus/frame.h` | DI annex A, "Frame checks" (decision D-241) |
| The compiled form of a channel, device and point | `scada/drv_modbus/binding.h` | CS A.1 to A.4 (D-242) |
| The frame protocol: `configure`, the caps, `plan`, and the read path over TCP (`encode`, `frame_state`, `decode`) | `scada/drv_modbus/protocol.h` | DI 2.2, annex A; CS A.6 (D-242) |
| The process: its name, command line, transports and run (`run_process`), for the executable `services/scada-drv-modbus` | `scada/drv_modbus/process.h` | DI 10, CS 12.2 (D-257) |

`configure` binds every address shape of CS A.2, and compiles the write
lists of CS A.5 as data. An address's own `device_time` is the
framework's to compile (D-245). A `string` has its `padding` (`nul` or
`space`) stripped from its end, NULs without the key (CS 0.20); `ascii` and `utf8`
text is a view of the
frame, and `latin1`, `bytes` (lower-case hex) and a string in another
order are written into the decode text buffer, for which the device
declares twice its frame (DI 2.2; D-256). `encode` sends the write lists
with functions 5, 6, 15 (one coil) and 16, and `decode` maps each answer
to annex A's outcome (D-257). No encoding of CS A.5 writes several coils,
so function 15 is sent for one coil only (D-257, choice 1). The protocol
frames RTU too (#106, slice r-1; D-288): on an `rtu` or `rtu_over_tcp`
channel a request is the unit id, the PDU and the CRC, with no transaction
id, and `frame_state` checks the unit id first, the function, a read's
byte count and the CRC; another unit's CRC-correct frame is STALE. Unit ids
outside 1 to 247 are not sent on a serial line. Not yet: such a channel is
bound, then not run: the compile disables it and the driver logs
`driver-channel-not-run` with the reason at each start (D-244, D-257),
until slice r-3 gives it its transport.

The code is written in-house; it uses no third-party Modbus library.

## How to test it

```
cmake --build --preset dev --target scada-drv-modbus-unit-test \
  scada-drv-modbus-alloc-test frame_fuzz configure_fuzz decode_fuzz
ctest --preset dev -R 'scada-drv-modbus|frame_fuzz|configure_fuzz|decode_fuzz'
```

The process test `scada-drv-modbus-process-integration-test` runs the
executable against scada-tagd and scada-modbus-sim (D-257), one CTest test
per suite: `ModbusProcess` (a generation change of two channels included)
`ModbusConformance`, the conformance tests of DI 15 that depend on the
protocol, `ModbusScheduling`, the plan and the scheduler on the wire
(tests 10, 12 to 14), `ModbusWrites`, a write on the wire that times out,
loses its connection, waits behind a reconnect or meets a gateway's
exception (tests 24, 25, 36, 41 and 46), `ModbusCommands`, the command
path with Modbus outputs (tests 21 to 23, 26 to 28 and 43), and
`OfFiveAndTwenty/ModbusGateway`, one dead unit
and a silent gateway behind a gateway of 5 and of 20 units (test 35), with
the simulator driven through its control socket. Which DI 15
test runs where is in `conformance.md`, the conformance index, which
`scada-drv-modbus-conformance-index` checks against DI 15 and the sources.
`scada-drv-modbus-counted` is the driver with the counting operator new of
D-240, for the memory gate's runs
(`ctest --preset perf -R scada-drv-modbus-memory-perf-test`, D-268).

The unit tests compile expanded files with the framework's compile step,
as the driver does, and the corpus's pinned Modbus files with it. The
golden vectors' bytes half (DI conformance test 5) lives in the shared file
`libs/scada-driver/tests/golden/driver-vectors.txt`, in the lines with
`bytes=` and `binding=`. `scada-drv-modbus-alloc-test` checks that
`configure` and `plan` of a device of 65,536 points take no block of
128 KiB or more from the heap (not in the sanitizer builds). Each
fuzz target replays its seed corpus (`fuzz/corpus/<target>`) in every
build, and fuzzes in the `fuzz` build (`ctest --preset fuzz`).
