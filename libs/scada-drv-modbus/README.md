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
byte count and the CRC; another unit's CRC-correct frame is STALE. On both
channel types unit ids are 1 to 247 (CS A.1, 0.24): `configure` refuses any
other, and none is sent in RTU framing. An `rtu_over_tcp` channel runs
over a TCP connection to its `host` and `port` (slice r-3b). An `rtu`
channel runs on the serial port `device` with its `baud`, `parity` and
`stop_bits` (slice r-3c; `SerialTransport`, DI 7.2). `configure` refuses a
`baud` that is not a standard terminal rate (CF-641, D-381), as validation
does. A port the driver's
user may not open is logged as `driver-connection-refused` with the reason
`no access (install option SCADA_SERIAL_GROUP)` (docs/install.md).

The code is written in-house; it uses no third-party Modbus library.

## A gateway whose serial side died

When a gateway keeps its TCP connection but none of its `E` units answers
any more, the driver asks each unit in turn, one time-out each, and a
retry waits behind the other units' polls (DI 6.2, D-138). So:

- Each unit's points go COMM_FAIL within `retries` x `timeout` of its own
  first time-out (D-140), which comes in the first round: the last unit's
  about `E` x `timeout` after the failure. With the defaults (time-out
  1 s, retries 2) and 100 units on one connection: the first after 3 s,
  the median after 53 s, the last after 102 s.
- The connection is closed by the run of time-outs (DI 7.3) after about
  (1 + `retries`) x `E` x `timeout`: 324 s for 100 units.
- Until a point is COMM_FAIL it keeps its last value. `max_age` makes it
  STALE sooner. A site bounds these times with `max_age` on every point
  that matters, a `timeout` near the gateway's real latency, and fewer
  units per connection (D-138, D-290).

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
64 KiB or more from the heap (not in the sanitizer builds). Each
fuzz target replays its seed corpus (`fuzz/corpus/<target>`) in every
build, and fuzzes in the `fuzz` build (`ctest --preset fuzz`).
