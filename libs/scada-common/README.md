# libscada-common

Code shared by every component (reference 3.3): error values, structured
logging (reference 14.6), clocks, an owning file descriptor, an owning memory
mapping and the real-time annotation.

## What it does

- `Status` and `Result<T>`: errors returned as values. A `Status` is a code
  plus a fixed message; it never allocates, so real-time code may return it.
- `Logger`: structured log records (severity, message, up to 8 key/value
  fields) to the systemd journal, with the standard error stream as fallback.
- `realtime_ns()` and `monotonic_ns()`: `CLOCK_REALTIME` and `CLOCK_MONOTONIC`
  in nanoseconds.
- `Fd`: owns a file descriptor and closes it.
- `MappedRegion`: owns a shared mapping of a file, read-only or read-write,
  and removes it. It hands out the mapped bytes as a span; what the bytes
  mean is the business of the caller.
- `shared_memory.h`: the reviewed helpers that place structures on mapped
  memory and access fields other processes change (`shared_at`,
  `load_shared`, `store_shared`, the fences and the rest; coding standard,
  section 9). Only `libs/scada-tag/` and `libs/scada-io/src/sim_state.cpp`
  may include it; the `check` target refuses any other include (D-309).
- `json::Reader` and `json::Writer` (`json_strings.h`): a strict subset of
  JSON with strings only, the form of the files `scada-conf` writes beside a
  configuration tree (decision D-191): UTF-8 without a byte order mark,
  objects, arrays, strings and, where the caller allows it, `null`; no
  number, `true` or `false`, no duplicate key, the escapes of RFC 8259 only,
  no U+0000. The reader is a pull reader for untrusted input: the size,
  depth, string and key limits are checked before the work they bound, and
  it holds one string and the keys of the objects it is in. It has a fuzz
  target, `json_strings_fuzz`.
- `LargeAllocator<T>`, `LargeVector<T>`, `LargeString`
  (`large_allocator.h`): a standard allocator for the large containers of
  configuration load, compile and engine build (decision D-240). A block of
  64 KiB or more is an anonymous mapping of its own, returned whole when
  freed; a smaller one comes from operator new. It keeps a generation
  change's resident peak independent of where small heap blocks fall. Not
  for real-time code: it makes system calls. Like every standard allocator
  it throws `std::bad_alloc` when memory runs out; the code that uses it
  catches it at its own boundary.
- `thread_policy.h`: the normal scheduler for a thread that is not real
  time, whatever its creator's policy: `start_normal_thread` creates one
  under SCHED_OTHER (or its creator's, said so, where SCHED_IDLE may not
  be left), and `use_normal_scheduler` is a std::jthread's first statement
  (D-349).
- `panic()`: ends the process after a broken invariant.
- `SCADA_RT`: the annotation that marks a function as real-time (`CLAUDE.md`,
  "Real-time code"). The library does not enforce the real-time rules itself;
  the `check` target does, see `tools/check/README.md`.

It does not provide `narrow<T>` (coding standard, section 5); it is added by
the first issue that needs it.

No exception leaves the library. Functions that can fail return `Status` or
`Result<T>`.

## Logging behaviour

- `Logger::log` copies the record into a queue of fixed size and returns. A
  worker thread hands records to the sink, so a caller never waits for the
  journal or a pipe.
- If the queue is full, the new record is dropped and counted. When the sink
  accepts records again, one `WARNING` record reports the count in the field
  `DROPPED`.
- Limits per record: message 384 bytes, key 32 bytes, value 96 bytes, 8
  fields. Longer text is cut at a UTF-8 character boundary. Default queue
  capacity: 256 records, about 1.5 KiB each.
- Field keys follow the journal's rule (`A-Z`, `0-9`, `_`, starting with a
  letter). A field with an invalid or reserved key is omitted.
- The journal sink sends one non-blocking datagram per record in the journal's
  native protocol, with `MESSAGE`, `PRIORITY`, `SYSLOG_IDENTIFIER`,
  `SCADA_TIME_NS` (creation time, `CLOCK_REALTIME`) and the record's fields.
- The stream sink writes one line of at most 4096 bytes, with control
  characters escaped, and gives up after 100 ms if the stream is not writable.
- `make_default_sink()` uses the journal when the service manager connected
  the standard error stream to it (`JOURNAL_STREAM`), otherwise the standard
  error stream.
- `Logger::log` takes a mutex and reads the clock, so it is not allowed in
  real-time code. A thread that must never wait (a real-time thread, or one
  that writes a heartbeat or a tag) logs through a `LogQueue` of its own,
  made by `Logger::make_queue`: a lock-free single-producer ring whose
  `push` allocates nothing, takes no lock and makes no system call, and
  takes the record's time from the caller. The logger's thread drains every
  queue at least every 20 ms (`LOG_QUEUE_POLL_MS`), so a queued record
  reaches the sink within about that time; records of different queues
  arrive in drain order, each with its own time. One thread only may push
  into a queue; a second one ends the process. A full queue drops and
  counts the record, in `Logger::dropped` and a `DROPPED` notice of its
  own, which names the queue when it has a name; `full` tells the producer
  beforehand. `dropped`, `sink_failures` and `pending` take no lock.
  `flush` and the destructor wait for the queues too. A Logger without
  queues does not poll. The queue is shared
  with its producer, so a producer that outlives the Logger pushes into a
  queue nobody drains, never into freed memory.

## Interfaces

- Public headers in `include/scada/common/`, namespace `scada`: `status.h`,
  `result.h`, `log.h`, `clock.h`, `fd.h`, `mapped_region.h`, `panic.h`,
  `static_string.h`, `realtime.h`, `cpu_relax.h`, `sha256.h`,
  `config_id_stream.h`, `json_strings.h`, `large_allocator.h`.
- `sha256.h` holds SHA-256 (FIPS 180-4), checked against the vectors of
  the standard. It identifies a tag set and makes configuration's short
  names; it protects no secret (decision D-160).
- `config_id_stream.h` holds `ConfigIdStream`, the streaming digest of a
  configuration tree's `config_id` (configuration schemas 12.8), here so that
  `libscada-conf` and `libscada-confcommit` share one encoding without the
  second linking the first (decision D-210).
- `cpu_relax.h` holds `cpu_relax()`, the pause for a short retry loop in
  real-time code: `pause` on x86-64, `isb` on ARM64 (decision D-31; the
  build option `SCADA_ARM64_PAUSE=yield` selects `yield` for measurement).
  It is the one place outside the I/O HAL that names a processor
  instruction (decision D-29).
- Uses the journal socket `/run/systemd/journal/socket`.
- No contract; decisions D-9, D-14, D-15, D-29, D-31, D-160, D-191, D-210 and D-240 in
  `docs/decisions.md`.

## How to use it

Link the CMake target `scada::common`:

```cmake
scada_add_library(scada-example SOURCES src/example.cpp DEPENDS scada::common)
```

```cpp
#include "scada/common/log.h"

scada::Result<int> parse_port(std::string_view text);  // returns a value or a Status

auto sink = scada::make_default_sink();
if (!sink.ok()) { return sink.status(); }
auto logger = scada::Logger::create(std::move(sink).value(), {"scada-example"});
if (!logger.ok()) { return logger.status(); }

logger.value().log(scada::LogLevel::WARNING, "device not answering",
                   {{"DEVICE", name}, {"ATTEMPT", std::to_string(attempt)}});
```

## How to test it

```
ctest --preset dev -R 'scada-common|journal_stream'
```

- `scada-common-unit-test`: the unit tests. They need no fixture; the sink
  tests create a pipe and a datagram socket in a temporary directory in place
  of the journal.
- `journal_stream_fuzz`: fuzz target for the parser of `JOURNAL_STREAM`, in
  `fuzz/`. `ctest --preset fuzz` fuzzes it for 60 s; every other build replays
  its seed corpus as `journal_stream_fuzz-corpus`.
