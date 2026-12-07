# libscada-modbus-sim

The Modbus TCP simulator of the driver interface contract, section 14
(issue #105, decision D-243): a separate process that serves simulated
devices over real TCP sockets on the loopback address, driven by the test
through a control socket, never by the driver under test. The executable is
`scada-modbus-sim` (`services/scada-modbus-sim`); this library holds all of
it. It is a test tool, never part of the product image.

| Part | Header |
| --- | --- |
| The server side of the frame: request parse, answers | `scada/modbus_sim/frame.h` |
| One device: tables, gaps, ranges, faults | `scada/modbus_sim/device.h` |
| The control commands and the map file's lines | `scada/modbus_sim/command.h` |
| The server: listeners, connections, timing, the control socket | `scada/modbus_sim/server.h` |
| The command line and the executable's life | `scada/modbus_sim/options.h` |

The frame code is written apart from the driver's (`libscada-drv-modbus`),
so that a mistake in one is not mirrored in the other.

## Running it

```
scada-modbus-sim --listen gw --listen meter:1502 --control /tmp/sim.sock \
    --map devices.txt
```

Each `--listen NAME[:PORT]` opens a listener on 127.0.0.1 (no port or 0:
any free port). It prints, one line each, with the `CLOCK_MONOTONIC` time in
nanoseconds where an event has one:

| Line | When |
| --- | --- |
| `listening NAME PORT` | a listener is open |
| `control PATH` | the control socket is open |
| `ready` | the map is applied; requests are served |
| `accepted NAME CLIENT` | a connection is taken; CLIENT counts from 1 |
| `refused NAME` | a connection past `max_connections` is closed at once |
| `request TIME NAME CLIENT UNIT FUNCTION ADDRESS QUANTITY TID` | a whole request was read |
| `answer TIME NAME CLIENT BYTES` | an answer was written |
| `closed TIME NAME CLIENT WHY` | `peer`, `fault`, `broken`, `idle`, `command` or `error` |
| `stopped NAME`, `reading NAME` | a stop of reading begins, and ends |

SIGTERM, SIGINT or SIGHUP end it with status 0; it exits 1 when it cannot
serve and 2 for a usage error or a map line that is not carried out.

## Commands

One per line on the control socket, answered `ok` or `error REASON`; a map
file holds the same lines (`#` starts a comment line). Numbers are decimal
or `0x` hex. L is a listener's name, U a unit id (0 to 255), TABLE one of
`coil`, `discrete`, `input`, `holding`.

The control socket is its owner's only (mode 0600). A line longer than
4,096 bytes drops its client. At start, a socket file nobody listens on is
replaced; a socket in use, or any other file at the path, is refused
(D-243).

| Command | Effect (DI 14 item) |
| --- | --- |
| `device L U [gap illegal\|zero\|sentinel V]` | A device on unit U; what it answers for an address it does not map (6) |
| `set L U TABLE ADDRESS VALUE...` | Values from ADDRESS on (1, 10) |
| `ramp L U TABLE ADDRESS STEP PERIOD_MS` | A register counting STEP per PERIOD_MS (1) |
| `range L U atomic TABLE FIRST LAST` | A read covering part of it is refused with 03 (6) |
| `range L U side_effect TABLE FIRST LAST` | Read once per client, then 0 for that client until set again (7) |
| `range L U write_only TABLE FIRST LAST` | Never read: 02 (7) |
| `fault L U KIND [VALUE] [function F] [addresses FIRST LAST] [times N]` | Below; the first fault that matches decides (2, 4) |
| `clear L U` | Removes the device's faults |
| `restart L U MS` | Silent for MS ms, then the first values set again (2, 10) |
| `listener L refuse` / `accept` | Connections refused (the socket closed), and taken again on the same port (2) |
| `listener L silent` / `answer` | Requests read and never answered, then answered again (2) |
| `listener L close` | Every open connection closed now (2) |
| `listener L stop_reading MS` | Nothing read for MS ms, then read again (3) |
| `listener L idle_close MS` | A connection idle for MS ms is closed; 0 never (5) |
| `listener L max_connections N` | A connection past N open ones is closed at once (5) |

Fault kinds: `delay MS` (answer late), `silent`, `exception CODE`,
`broken` (protocol id 1), `short` (a read's answer one data byte short,
its byte count and length lowered to match), `other_tid`, `other_unit`,
`oversize` (300 bytes that claim the longest length), `close`,
`max_quantity N` (a read of more than N units: 03), `min_interval MS` (a
request within MS ms of the device's last: busy, 06).

A second master (item 9) is any other connection to the same listener, or
the test's own `set`. Every request is reported in order with its time
(item 11). Writes (functions 5, 6, 15, 16) are answered "illegal function"
until the write path (#105, slice g) adds them and the write faults of
item 8.

## How to test it

```
cmake --build --preset dev --target scada-modbus-sim-unit-test scada-modbus-sim-process-test request_fuzz scada-modbus-sim
ctest --preset dev -R 'scada-modbus-sim|request_fuzz'
```

`scada-modbus-sim-process-test` runs the executable over real sockets.
`request_fuzz` fuzzes the request and command parsers in the `fuzz` build
and replays its corpus elsewhere.
