# libscada-modbus-sim

The Modbus simulator of the driver interface contract, section 14 (issues
#105 and #106, decisions D-243 and D-288): a separate process that serves
simulated devices in Modbus TCP over real TCP sockets on the loopback
address, and in Modbus RTU over a pseudo-terminal or TCP (`rtu_over_tcp`),
driven by the test through a control socket, never by the driver under
test. The executable is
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
so that a mistake in one is not mirrored in the other: the RTU CRC here is
computed bit by bit, the driver's from a table.

## Running it

```
scada-modbus-sim --listen gw --listen meter:1502 --listen-rtu gwr \
    --pty bus --control /tmp/sim.sock --map devices.txt
```

Each `--listen NAME[:PORT]` opens a Modbus TCP listener on 127.0.0.1 (no
port or 0: any free port), each `--listen-rtu NAME[:PORT]` one in RTU
framing (`rtu_over_tcp`), and each `--pty NAME` a pseudo-terminal in RTU
framing. `--listen NAME:ADDRESS:PORT` (and the same for `--listen-rtu`)
binds the IPv4 ADDRESS instead of 127.0.0.1. The form is one argument:
NAME ends at the first colon, PORT follows the last, and ADDRESS is what
lies between, in dotted decimal; any other address (one with a NUL
included), a missing port, a port over 65,535 or an empty name is a usage
error (exit 2). Every usage error starts with the option and its value,
such as `--listen a:192.0.2:502: not an IPv4 address: 192.0.2`; an option
without its value is `--listen: no value after it`. A test that runs a
driver against a host address validation accepts puts that address in a
network namespace of its own and the simulator on it (decision D-293). It
is a test option, never a product one. At least one is needed. Names are shared: a name is used once
across all three. It prints, one line each, with the `CLOCK_MONOTONIC` time
in nanoseconds where an event has one:

| Line | When |
| --- | --- |
| `listening NAME PORT` | a listener is open |
| `pty NAME PATH` | a pseudo-terminal is open; PATH is the end a driver opens |
| `control PATH` | the control socket is open |
| `ready` | the map is applied; requests are served |
| `accepted NAME CLIENT` | a connection is taken; CLIENT counts from 1 |
| `refused NAME` | a connection past `max_connections` is closed at once |
| `request TIME NAME CLIENT UNIT FUNCTION ADDRESS QUANTITY TID` | a whole request was read; TIME is when its first byte was read; TID is 0 on RTU |
| `answer TIME NAME CLIENT BYTES` | an answer was written; TIME is just before its first byte was |
| `discarded TIME NAME CLIENT BYTES` | RTU: bytes that are no frame (a wrong CRC) were dropped, unanswered |
| `hangup TIME NAME`, `opened TIME NAME` | a pty's other end was closed (the master is kept open), and is open again |
| `vanished TIME NAME`, `vanish failed NAME` | a `close` fault hung the pty's line up, or could not |
| `closed TIME NAME CLIENT WHY` | `peer`, `fault`, `broken`, `idle`, `command` or `error` |
| `stopped NAME`, `reading NAME` | a stop of reading begins, and ends |

From an answer's time to the next request's, a test measures the gap on
the line plus the simulator's own read and write times: assert lower bounds
only (D-288).

A pty is served as one connection with its own CLIENT number. Its master is
non-blocking, closed on exec and never the simulator's controlling terminal.
When the driver closes its end, the master is kept open and the path stays
the same for the driver's reopen. A pty takes `listener L silent`,
`answer` and `stop_reading`; `refuse`, `accept`, `close`, `idle_close` and
`max_connections` are refused. A `close` fault hangs the line up instead
(#106, r-3c): `TIOCVHANGUP` on the pty's other end, so that the driver's
open port reads end of file and fails to write, as a USB adapter pulled
out does, while the master and the path stay. It needs root
(CAP_SYS_ADMIN) and says `vanished TIME NAME`, or `vanish failed NAME`.

`--pty-owner UID` gives each pty's other end to the user UID, mode 0600,
before its `pty` line is written, so that a driver run as that user opens
it (#106, r-3c; the root tests). It needs the right to change the owner:
root, or UID the simulator's own user. Without it, the pty is the
simulator's user's. It is given once, with at least one `--pty`; a value
that is no user id up to 4,294,967,294 is refused as `--pty-owner VALUE:
not a user id`, a second one as `--pty-owner VALUE: --pty-owner given
twice`.

On RTU a frame is split by its length and CRC, as a driver splits its
answers: a read and a write of functions 5 and 6 are 8 bytes, a write of 15
or 16 is 9 bytes and its byte count, another function the shortest run that
ends in its CRC (answered "illegal function"). A unit 0 request is a
broadcast: reported, never answered.

SIGTERM, SIGINT or SIGHUP end it with status 0; it exits 1 when it cannot
serve and 2 for a usage error or a map line that is not carried out.

## Commands

One per line on the control socket, answered `ok` or `error REASON`; a map
file holds the same lines (`#` starts a comment line). Commands come only
from the test's own map file and control socket, never from outside, so
their parser has no fuzz target (the command line, which is outside input,
has one). Numbers are decimal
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
| `range L U atomic TABLE FIRST LAST` | A read or a write covering part of it is refused with 03: a value split, a write of the wrong quantity (6) |
| `range L U side_effect TABLE FIRST LAST` | Read once per client, then 0 for that client until set again (7) |
| `range L U write_only TABLE FIRST LAST` | Never read: 02; written as any other address (7) |
| `fault L U KIND [VALUE] [function F] [addresses FIRST LAST] [after N] [times N] [late MS]` | Below; the first fault that matches decides, after letting its first `after` matching requests pass untouched (2, 4, 8). `late MS` only with `exception`: the exception answered MS ms late |
| `clear L U` | Removes the device's faults |
| `restart L U MS` | Silent for MS ms, then the first values set again; writes still to be applied late are dropped (2, 10) |
| `writes L U TABLE ADDRESS` | Answered `writes N`: the writes the device answered as done that covered the address, ignored ones included (8) |
| `listener L refuse` / `accept` | Connections refused (the socket closed), and taken again on the same port (2) |
| `listener L silent` / `answer` | Requests read and never answered, then answered again (2) |
| `listener L close` | Every open connection closed now (2) |
| `listener L stop_reading MS` | Nothing read for MS ms, then read again (3) |
| `listener L idle_close MS` | A connection idle for MS ms is closed; 0 never (5) |
| `listener L max_connections N` | A connection past N open ones is closed at once (5) |

Fault kinds: `delay MS` (answer late), `silent`, `exception CODE` (with
`late MS`, answered that late: a gateway's 0x0B for a unit that is gone,
after its own time-out; #108),
`broken` (TCP: protocol id 1; RTU: both CRC bytes inverted), `short` (a
read's answer one data byte short, its byte count and length lowered to
match), `other_tid` (no effect on RTU, which has no transaction id),
`other_unit`, `oversize` (300 bytes: TCP, claiming the longest length;
RTU, the unit id, the function and a byte count of 255), `close`,
`max_quantity N` (a read of more than N units: 03), `min_interval MS` (a
request within MS ms of the device's last: busy, 06). For writes (item 8):
`ignore` (answered as done, nothing applied), `clamp LOW HIGH` (each
register written kept within LOW to HIGH), `apply_late MS` (answered at
once, applied MS ms later, which a read shows); refuse, busy, unanswered and
late are `exception CODE`, `min_interval` or `exception 6`, `silent` and
`delay` with `function`, and a list applied in part is a fault with
`after N`. `short` on a write takes the last byte off its echo;
`echo_address` and `echo_value` apply the write and echo its address, or
its value (5, 6) or quantity (15, 16), plus one (D-285). In any framing
(D-288): `noise BYTES [VALUE]` (that many bytes of VALUE, 0x00 by default,
just before the answer; a unit id as VALUE gives "requested unit, wrong
function" on the line) and
`split BYTES MS` (the answer written BYTES at a time, MS ms apart).

A second master (item 9) is any other connection to the same listener, or
the test's own `set`. Every request is reported in order with its time
(item 11), a write's with its address and quantity. Writes (functions 5,
6, 15 and 16) are applied to the coils and holding registers and answered
with their echo: address and value (5, 6) or quantity (15, 16). A write of
an address the device does not map (with `gap illegal`) is 02; a write
whose byte count or length does not fit its function, of a quantity past
the function's limit (1,968 coils, 123 registers) or a coil value other
than 0xFF00 or 0x0000, is 03.

## How to test it

```
cmake --build --preset dev --target scada-modbus-sim-unit-test scada-modbus-sim-process-test request_fuzz rtu_request_fuzz modbus_sim_options_fuzz scada-modbus-sim
ctest --preset dev -R 'scada-modbus-sim|request_fuzz|modbus_sim_options_fuzz'
```

`scada-modbus-sim-process-test` runs the executable over real sockets and
a real pseudo-terminal. `request_fuzz` fuzzes the TCP request and command
parsers, `rtu_request_fuzz` the RTU request parse, and
`modbus_sim_options_fuzz` the command line, in the `fuzz` build; each
replays its corpus elsewhere.
