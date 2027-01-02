# Contract: driver interface

| | |
| --- | --- |
| Contract version | 0.80 |
| Status | Accepted for phase 2 implementation; becomes 1.0 when phase 2 passes its acceptance tests. Ruled by the product owner on 2026-11-23 (section 18; issue #99, P2-02) |
| Implements | Reference architecture 1.2, sections 6, 8.1 and 14.4; tag database contract 2.0, sections 6, 6.3, 9 and 9.5 |
| Owners of this contract | `libscada-driver`; every `scada-drv-<protocol>` and `scada-io` |
| Meets | Configuration schemas contract (`config-schemas.md`, #98), at the points of section 17 |

This contract fixes the boundary between `libscada-driver` (the framework)
and a protocol implementation, and the behaviour of every driver process,
exactly enough that a protocol can be written and tested against the
framework, and the framework against a test protocol, each on its own.

Version 0.5 is accepted for phase 2 implementation and becomes 1.0 when
phase 2 passes its acceptance tests (contracts `README.md`). The places
marked **ruled by the product owner** were conflicts with the reference
document or choices the reference left to a person; the product owner
ruled them on 2026-11-23, and section 18 records each ruling. Reference
1.2 carries the changes they make to the reference. The places marked **review by
a person** touch command handling, select before operate, fail-safe or
restart behaviour, or secrets (`CLAUDE.md`, "Safety and security rules").

Input from the field: the device survey of 2026-11-22 (not in the
repository). It reviewed manuals of protection relays, inverters, plant
loggers and controllers, meters and serial sensors over several protocols.
Its findings are described here generically; every example is invented.

## 1. Conventions

- **must**, **should** and **may** as in the reference document (section 1).
- **Phase 2** marks what `libscada-driver` (#104), the Modbus driver (#105,
  #106) and `scada-io` (#107) implement. **Room** marks a part whose shape
  this contract fixes now and which a later phase implements; a phase 2
  protocol inherits a default for it. Section 16 lists every part with its
  phase.
- **CS** is the configuration schemas contract (`config-schemas.md`). CS owns
  every configuration key: its name, type, default, range and validation
  code (CF-, CW-), in its table of shared keys (CS 4.10) and its section 10.
  This contract cites keys by name and defines behaviour only. Where this contract names a default, it is CS's default restated,
  and CS wins if the two differ.
- **TD** is the tag database contract (`tag-database.md`), version 2.0. Its
  layout version 2 is frozen (TD 14.1); it differs from layout version 1
  only in the request id encoding (TD 14.2), and this contract uses request
  ids only by comparing them: nothing here changes a shared
  structure, a stored enumeration, a quality flag or a limit that readers
  validate. Where the survey asked for one, this contract gives the
  workaround.
- C++ below shows the interface of `libscada-driver`. Names follow
  `CLAUDE.md`. Every function of the interface is `noexcept`, and every
  `Status` and `Result<T>` is `[[nodiscard]]` (coding standard 7): no
  exception crosses the interface in either direction. A protocol that wraps
  a throwing library catches at its own call site.
- Times are as in TD: `*_time_ns` is `CLOCK_REALTIME` (UTC), `*_mono_ns` is
  `CLOCK_MONOTONIC`. Every timeout, age, deadline and period uses monotonic
  time.
- A **request** is one exchange with a device: one frame sent, its answer
  received or its timeout passed. A **transaction boundary** is the moment
  between two requests of a channel. It is the only point at which a worker
  serves orders, applies pacing, marks STALE, takes a reload, pauses for
  detach or stop, and moves its progress counter. Wherever this contract
  says "at the next boundary", that is at most the end of the current
  request.

## 2. Scope, threads and the protocol interface

### 2.1 What the framework does and what the protocol does

| Concern | Framework (`libscada-driver`) | Protocol |
| --- | --- | --- |
| Configuration | Loads the expanded configuration of its generation (17, B-12), owns the common keys of each point | Validates and compiles its binding (`configure`) |
| Tag database | Attach, heartbeat, notify, every tag write, the restart rewrite (9.1), the generation change | Never calls `libscada-tag`; never sees a handle |
| Transport | Opens, watches and closes the connection; sends; receives; deadlines; frame time; abortive close (7) | Nothing in phase 2. Room: a session protocol owns its transport (2.7) |
| Requests | Schedules every request: orders first, poll groups, pacing, keep-alive, probes, retries, split (6) | Plans the requests of a device; encodes a request; finds the end of an answer; decodes it |
| Samples | Invalid markers, scaling, bits, enumerations, counters, quality rules, STALE, tag writes (5) | Decodes an answer into raw samples with one outcome each |
| Failure | Counts failures, demotes and recovers devices, startup grace (7) | Classifies each answer (value, exception, refusal) |
| Commands | Every check of 8.2, selections, expiry, rate limits, value conversion, results | Encodes the writes of an order; classifies the answer |
| Diagnostics | Publishes every diagnostic tag (11) | Reports counts and codes |
| Reload | Builds the new compiled configuration aside, swaps it at a boundary (12) | Compiles a binding |

Protocol specifics do not pass the framework (reference 3.3): above the
driver there are only tags and write requests. No type of a protocol library
appears in this interface (reference 16.3).

### 2.2 The unit of the interface is one request

Decision D-93. The framework owns the device exchange; the protocol
supplies its planning, encoding and decoding as pure functions. Pacing,
writes first, retries, the split of a refused block, keep-alive, the
exclusive sequence of a select and operate, and the counts per request are
then written once, in the framework, and every protocol gets them.

```cpp
namespace scada::driver {

// What encode returns.
struct EncodeResult {
  enum class Kind : std::uint8_t { OK, REFUSED };  // REFUSED: the request cannot be encoded
  Kind kind = Kind::REFUSED;
  std::size_t length = 0;            // bytes written into the TxBuffer when OK
  std::size_t expected_max = 0;      // the longest answer this request allows (7.1)
};

// What frame_state returns, given the bytes received so far.
struct FrameState {
  enum class Kind : std::uint8_t {
    NEED_MORE,   // incomplete; `need` more bytes at least (1 if unknown)
    COMPLETE,    // a whole answer of `length` bytes for this request
    STALE,       // a whole frame of `length` bytes that answers an earlier
                 // request (an older transaction id), or another unit:
                 // discard it, keep waiting
    BROKEN       // not a valid answer: the framework discards input (7.1),
                 // and on `tcp` closes the connection (7.3)
  };
  Kind kind = Kind::NEED_MORE;
  std::size_t need = 1;
  std::size_t length = 0;
  // STALE: the unit id the frame carries when it tells whose it is (a
  // frame of another unit); none when it does not (a TCP answer of an
  // older transaction). For the record of 11.3 (0.26).
  std::optional<std::uint32_t> received_unit;
};

// What decode returns. For a read, the per-point outcomes of 5.2 go to the
// sink; the kind tells the framework what to do with the request. For a
// write, the kind is the write's outcome.
struct DecodeResult {
  enum class Kind : std::uint8_t {
    SAMPLES,      // read: answered; samples delivered to the sink
    SPLIT,        // read: the whole request refused as an illegal address:
                  // use its split form once (6.3)
    ABSENT,       // read: the request's points are not on this device (5.2, 3)
    DEVICE_INVALID, // read: the device answered that it cannot serve the
                  // values now (5.2, 4)
    BUSY,         // read or write: the device is busy and did not execute
    UNREACHABLE,  // read or write: a gateway answered that it cannot reach
                  // this unit and did not forward the request; counts
                  // toward that unit's demotion only (7.4)
    TARGET_SILENT, // read or write: a gateway answered that it forwarded
                  // the request and this unit did not answer; on a read as
                  // UNREACHABLE, except that on a `side_effect` range it is
                  // a loss (7.3); on a write the write may have been carried
                  // out (8.8); counts toward that unit's demotion only (7.4)
    WRITE_OK,     // write: accepted
    REFUSED,      // write: refused; `reason` of 8.8 and `raw`
    BROKEN,       // a complete frame whose content is not valid; samples
                  // already delivered for it are dropped, not written
    ECHO_MISMATCH // write: an answer of the normal form whose echo of the
                  // request (address, value or quantity) differs; decode
                  // puts what was sent and echoed in DeviceState::echo.
                  // Treated exactly as BROKEN (TIMEOUT NO_RESPONSE, 8.8;
                  // an abortive close on a stream, 7.3; counted as a broken
                  // answer; never sent again, except the fail-safe repeat
                  // of 8.13.4, as after a write time-out), and logged
                  // (11.3). On
                  // a read, as BROKEN with no record (0.20)
  };
  Kind kind = Kind::BROKEN;
  std::uint16_t reason = 0;          // a reason of 8.8, for REFUSED; for
                                     // a read's whole-answer
                                     // DEVICE_INVALID, REJECTED_MODE marks
                                     // an answer that refuses service (3.5,
                                     // 7.4), any other value none
  std::uint16_t raw = 0;             // the protocol's code, for REFUSED
};

// A frame protocol: request and answer over a transport the framework owns
// (TCP, serial, RTU framing over TCP). Phase 2: Modbus TCP and RTU.
// The object holds no mutable state. It is called from the main thread and
// from every channel worker at once; all mutable state lives in the
// framework's objects: ChannelState (per connection) and DeviceState.
// DeviceState holds, besides a protocol's session state, `echo`: what a
// write sent and what its answer echoed (the first unit's address, the
// value of one unit, the units), which decode fills before it returns
// ECHO_MISMATCH and the framework reads at once for the record (0.20).
class FrameProtocol {
public:
  virtual ~FrameProtocol() = default;

  // Main thread, or the driver's check mode run by scada-conf at validation
  // (10, 17 B-12). Allocates; no I/O.
  // Validates every binding and compiles it into a new CompiledConfig,
  // built aside: the running configuration is not touched. Errors go to
  // `errors`, each with file, line and a CS code. An allocation failure is
  // returned as RESOURCE_EXHAUSTED, never thrown (see below).
  [[nodiscard]] virtual Status configure(const DriverConfig& config,
                                         CompiledConfig& out,
                                         ConfigErrors& errors) const noexcept = 0;

  // Main thread. Static facts of a device and of each of its points (2.8).
  [[nodiscard]] virtual DeviceCaps device_caps(const CompiledDevice& d) const noexcept = 0;
  [[nodiscard]] virtual PointCaps  point_caps(const CompiledPoint& p) const noexcept = 0;

  // Any thread, read at a worker's set-up (0.33, D-322). The name of an
  // address space (a request's or a point's `space`) as the protocol's
  // configuration names it, for the records that name a range
  // (`driver-side-effect-lost`, 11.3); Modbus: "coil", "discrete",
  // "input", "holding". The view refers to static storage, valid for the
  // life of the process. Empty for a space the protocol does not name, and
  // by default: a record then leaves TABLE out.
  [[nodiscard]] virtual std::string_view space_name(std::uint32_t space) const noexcept {
    return {};
  }

  // Main thread. Groups the points of each poll group into requests within
  // the read rules (6.3). Each request carries its split form: the requests
  // it becomes if the device refuses it as a whole. Also names the device's
  // keep-alive and probe requests (6.5, 7.4). Allocates; an allocation
  // failure is returned as RESOURCE_EXHAUSTED, never thrown (see below).
  // OUT_OF_RANGE means only that points cannot be read within the request
  // limits, as `plan_blocks` gives it (6.6, 17.1); any other refusal uses
  // another code.
  [[nodiscard]] virtual Status plan(const CompiledDevice& d, const ReadRules& rules,
                                    ReadPlan& out) const noexcept = 0;

  // The protocol's CS code for an OUT_OF_RANGE refusal of `plan`, one of
  // its own (650 to 699; 17.1). The default, and any value outside that
  // range, is the framework's CF-641.
  [[nodiscard]] virtual std::uint16_t plan_refusal_code() const noexcept { return 641; }

  // Channel worker. Encodes one request (a planned read, or one write of an
  // order) into `out`, a buffer of the framework sized at configure. Takes
  // the next transaction id from `channel`, which is per connection, so
  // that two devices sharing a unit id never share an id, and records it in
  // `attempt`, the worker's per-attempt record: the planned request stays
  // immutable, and every attempt (a retry included) gets a new id.
  SCADA_RT [[nodiscard]] virtual EncodeResult encode(const CompiledDevice& d,
                                                     ChannelState& channel,
                                                     const Request& r,
                                                     Attempt& attempt,
                                                     TxBuffer& out) const noexcept = 0;

  // Channel worker. Given the bytes received so far for `r` and its
  // `attempt` (which carry the framing: the TCP header or RTU, and the
  // transaction id), says what they are. Never reads beyond `received`.
  SCADA_RT [[nodiscard]] virtual FrameState frame_state(const Request& r,
                                                        const Attempt& attempt,
                                                        std::span<const std::byte> received) const noexcept = 0;

  // Channel worker. Decodes a complete answer into raw samples (5.1), or
  // into the outcome of a write. `state` is the device's mutable protocol
  // state, owned by the framework's Device.
  SCADA_RT [[nodiscard]] virtual DecodeResult decode(const CompiledDevice& d,
                                                     DeviceState& state,
                                                     const Request& r,
                                                     const Attempt& attempt,
                                                     std::span<const std::byte> frame,
                                                     SampleSink& out) const noexcept = 0;
};

}  // namespace scada::driver
```

- `configure` and `plan` allocate. An allocation failure in either is
  returned as RESOURCE_EXHAUSTED, never thrown: the protocol catches
  `std::bad_alloc` at its own call site. The framework treats that status
  as out of memory, never as a refusal of the file: at the start and at a
  reload alike the load is retried after the back-off, `config_state` 0
  meanwhile, and at a reload the running configuration stays (10, 12;
  #301). Any other failing
  status of `plan` refuses the file at its device. The framework's block
  planner `plan_blocks`, which a protocol may call from `plan`, is
  `noexcept` and returns RESOURCE_EXHAUSTED with an empty plan when out of
  memory.
- **The code of a refused plan** (#136 D-6, D-384). `plan_blocks` returns
  OUT_OF_RANGE for exactly two refusals, points that cannot be read within
  the request limits (6.6): the points that must be read together (a
  `side_effect` or `exclusive` range's, or an `atomic` range's) exceed one
  request (`max_units` or `max_values`), or a value and its companions read
  two `side_effect` ranges in separate requests. Its other refusals are
  INVALID_ARGUMENT. A protocol's `plan` gives OUT_OF_RANGE for these only,
  passing `plan_blocks`' status on. The framework places a refused plan at
  the device, `device {name} cannot be planned: {reason}`, with the code
  `plan_refusal_code()` for OUT_OF_RANGE when it is 650 to 699, and CF-641
  otherwise (17.1). The Modbus protocol's is CF-650 (CS A.6).
- `SCADA_RT` on a virtual function is not inherited by an override: every
  override of `encode`, `frame_state` and `decode` repeats the annotation,
  and the `check` target reports an override that does not (#104 adds the
  rule).
- An answer that `frame_state` calls `STALE` is discarded, counted and
  logged (`driver-stale-frame`, 11.3; annex A); the request keeps waiting
  until its deadline.

**Decode text buffer.** A protocol that turns the bytes of an answer into
text that is not a view of the frame (another encoding converted to UTF-8,
bytes shown as hex, bytes reordered) writes that text into the sink's text
buffer and points the STRING sample at it.

- `text_buffer()` returns the free rest of the buffer.
- `text_used(n)` marks the first n bytes of that rest used.
- A protocol calls `text_buffer()` again for each sample. Text already
  written is never moved or overwritten within the answer.
- `clear()`, before each answer, resets the used count only. It never
  zeroes the buffer.
- A `text_used(n)` past the free part is a protocol fault. The framework
  clamps it, counts it, makes the sample DEVICE_INVALID, BAD with
  OUT_OF_RANGE, and never reads past the buffer.

The framework owns the buffer, one per channel, beside the sample sink. Its
size is the largest decoded-text bound (2.8) of the channel's devices that
is above that device's `max_frame_bytes`. A channel whose devices all keep
the default bound (`max_frame_bytes`) has an empty buffer. The buffer is
allocated when the channel's engine is built, at the start and in a
reload's room, never in a worker's step. Its content is valid until the
samples of the answer are processed (5.1, 5.5), as the frame is.

The buffer is for text conversions only. A protocol that decrypts or
decompresses (phase 3 and later) keeps scratch for the whole payload in its
own device state, sized at `configure` from its capabilities (2.8) within
`max_frame_bytes`, so that `decode` still allocates nothing.

**Ruled by the product owner on 2026-11-23 (X-10).** Reference 6.1 shows a
`ProtocolDriver` with `connect`, `disconnect`, `poll(Device&, PollGroup&,
Samples&)`, `on_unsolicited`, `write` and `read_now`, in which the protocol
does its own I/O and a poll group is one call. That shape lets the
framework act only between poll groups, so every protocol would implement
pacing, retries and writes-first itself (committee review). This contract
replaces it in phase 2 with the frame protocol above, in which the
reference's calls become framework functions (`connect` and `disconnect`
of the transport, the scheduled poll, `read_now`, the writes of an order)
built on `encode`, `frame_state` and `decode`.

The interface of `scada-io` is the HAL of reference 6.5 (section 13), not
a frame protocol.

**Protocols that receive unsolicited frames (room).** IEC 104 and DNP3 do
not fit the three calls as drawn: a frame says which device it is from only
after it is parsed, one request can have many answer frames, and the
master must send acknowledgements within the protocol's timers. Phase 9
adds, as a later minor version, a channel-level form: a frame test without
a request (`frame_state_unsolicited(ChannelState&, bytes)`), a decode that
names its device and may return "more frames follow", and a reply buffer
the framework sends at once. These two protocols may instead be session
protocols (2.7). The frame protocol of phase 2 does not claim to carry
them.

### 2.3 Calls, threads and bounds

| Call | Thread | May block on | Bound | `SCADA_RT` | Phase 2 Modbus |
| --- | --- | --- | --- | --- | --- |
| `configure` | Main, or the check mode (10) | Nothing; allocates | None (outside every cycle) | No | Must |
| `device_caps`, `point_caps` | Main | Nothing | None | No | Must |
| `space_name` | Any; read once, when the driver is built | Nothing | Constant | No | Should (Modbus: yes) |
| `plan` | Main | Nothing; allocates | None | No | Must |
| `encode` | Worker | Nothing | Pure computation over one request | Yes | Must |
| `frame_state` | Worker | Nothing | Linear in the bytes received, at most the largest legal frame | Yes | Must |
| `decode` | Worker | Nothing | Linear in the frame | Yes | Must |

No call of the protocol makes a system call, takes a lock, allocates or
logs. A protocol reports through return values and the sink, and the
framework logs (11.3).

### 2.4 Threads

| Thread | Count | Runs | Tag owner (CS 12.3) | Scheduler |
| --- | --- | --- | --- | --- |
| Main | 1 | Attach, heartbeat and the service manager's watchdog, the generation change, reload, the channel watchdog (2.6), process-level diagnostics, logging (11.3), signals, and from phase 5 the one producer of the process's events queue (8.13) | `drv-<protocol>` | Normal |
| Command | 1 | Takes every request from the `cmd` queues of the process (`scada_queue_next`), the checks of 8.2 that need no device, dispatch to the workers, every answer, the fail-safe triggers of 8.13 | None | Normal |
| Channel worker | 1 per channel | Every request of its channel: connect, sends, receives, writes; every tag write of the channel's devices; `scada_tag_notify` after each delivery | `drv-<protocol>.<C>` | Normal in phase 2 (2.5) |

- One owner per channel worker: an owner is one writing thread (TD 2), one
  channel one owner (reference 5.1). A device's point tags and its
  `sys.dev.<device>.*` tags, and the channel's `sys.drv.<channel>.*` tags,
  are written by the channel's worker; `sys.proc.<process>.*` by the main
  thread.
- **Request queues** are per driver process and source, as reference 5.1
  names them: `cmd.<protocol>.<S>` with its answer queue
  `result.<protocol>.<S>`, where `<S>` is `cmd` for `scada-cmd` or the
  short name `<T>` of a control task (CS 12.3). One queue per source keeps
  one producing thread per queue (TD 9). The command thread consumes them
  all with one wait set; a wait set holds at most 127 sources (TD 8.4), so
  a driver may have at most 126 sources, and CS refuses more (CF-1009). The command
  thread routes each request to its channel by the target handle.
- **In-process queues.** Between the command thread and each worker there
  are two pre-allocated single-producer, single-consumer lock-free queues:
  orders to the worker, outcomes back. Both have the capacity
  `max_pending_writes` of the channel (CS). A full order queue is answered
  at once REJECTED with reason `BUSY` (8.8): the command thread never waits
  on it. The worker posts exactly one outcome per order. The command thread
  admits an order to a channel only while the orders it admitted to that
  channel, minus the outcomes it has read from it, are below the capacity;
  otherwise it answers `BUSY`. So at most `max_pending_writes` outcomes can
  be unread, and the outcome queue is never full when the worker posts.
  Everything else the command thread needs from a worker is published in
  atomics, not queued: the device state of 3.5, and a connection epoch per
  channel, incremented at every connect, which a native selection records
  (8.6, rule 3).
- **Command thread wake.** The command thread waits on its wait set and on
  an eventfd that every worker signals after posting an outcome; it uses
  the wait set's descriptor (`scada_waitset_fd`, TD 13) and the eventfd in
  one `poll`.
- **Signals.** Every thread but the main thread blocks all signals; the main
  thread takes them synchronously (`signalfd`). A stop or reload signal
  never interrupts a worker's wait.
- **Stacks and memory.** A worker's stack is 256 KiB by default, set at
  thread creation; it is a build setting, larger under the sanitizer
  builds. A driver process locks its memory (`mlockall`) only when it has
  a real-time thread; in phase 2 only `scada-io` does (2.5).
- **Limits a driver unit needs**, as a function of its channel count N and
  its source count S: descriptors about 2N + 4S + 32 (a socket or port and
  an eventfd per worker, the queue mappings of TD 9.2), threads N + 3 (the
  wait set's waiter thread included) plus the logger. The installed units
  carry fixed limits sized for CS's `limits.max_channels` at its maximum
  (about 2,100 descriptors for 1,000 channels, above the usual soft limit
  of 1,024), read from a file the package installs; `scada-conf` warns when
  a tree needs more (CW-1015). A value
  computed from the tree cannot reach a unit file without root.

Decision D-82.

### 2.5 Real-time tier in phase 2

**Ruled by the product owner on 2026-11-23 (O-4, recorded in CS), as
drafted.**

`CLAUDE.md` says that code running in "the I/O scan" must not "make system
calls ... or do file or network I/O". An I/O scan cannot exchange anything
with hardware without the system calls of that exchange. This contract
takes, decision D-83:

- **Phase 2: the real-time tier is `scada-io` only** (reference 4.3 names it).
  Modbus workers run under the normal scheduler. Reference 7.5 already gives
  Modbus a realistic control period of 50 ms to several seconds, and a
  10 ms scan over RTU is not reachable at common rates (15 bytes take
  8.6 ms at 19,200 bit/s). Real-time protocol drivers and synchronous scan
  groups are room, added by a later minor version of this contract and of
  CS together (6.7).
- In a real-time thread, the functions that are not exchanges with
  hardware are `SCADA_RT`: in `scada-io`, the HAL backend's decode, scaling
  and filtering, the sample delivery and the tag writes, the take of
  orders from the in-process queue, the outcome hand-over. The exchange
  itself (the HAL's `read_inputs` and `write_outputs` system calls of 13.3)
  sits between them, unannotated, with its bound stated per backend and
  channel.
- `CLAUDE.md` and the coding standard are not changed by this contract.
  The wording `CLAUDE.md` would need for the exchange is with the lead,
  for the product owner.

What enforces the rules, honestly stated:

- **The `SCADA_RT` check** on `main` finds direct calls, inside a function
  marked `SCADA_RT`, to a deny-list: allocation functions, C stream
  output, standard mutexes. It does not follow calls into other functions,
  and does not know exceptions, `std::function`, `std::string`,
  `Logger::log`, blocking calls or system calls. A marked function that
  calls an unmarked helper which allocates passes the check. The annotation
  is therefore a marker for review and for the two tests below, not a
  proof.
- **Allocation test** (conformance test 3): an allocation counter per
  thread, at the level of `malloc` and of `operator new`, over the whole
  real-time thread for 10,000 cycles, including its error paths (a HAL
  read error, a full order queue, a stop). Expected: 0.
- **System-call trace** (conformance test 29): a trace of the real-time
  thread's system calls over the same cycles and error paths; the allowed
  set is the table of 13.3 for that backend. The test proves which calls
  were made on the paths it drove, and records the longest time spent in
  each under load; it proves nothing about paths it did not drive.
- Both tests are exempt from the sanitizer builds (the sanitizers allocate
  and make system calls on every thread) and run on the native runners of
  both architectures, never under user-mode emulation, where `ptrace` and
  `seccomp` do not work.
- `scada_tag_notify` makes system calls once a second and once a minute on
  the calling thread (#116, point 3), so a real-time thread does not call
  it. `scada-io`'s scan thread calls `scada_tag_notify_wake` (TD 8.4, 2.10;
  D-331) instead: once per cycle, every cycle, after its last channel, in
  the `SCADA_RT` hook that ends the cycle. It makes futex wakes only: one
  for each ring the thread wrote since its previous wake, none for a ring
  it did not write, and one on the process's `cycle_seq`. A cycle that wrote
  nothing costs that one wake, and a waiter on `cycle_seq` sees every
  cycle. A wake the kernel refuses is counted on the thread; the consumers
  still wake within 100 ms (TD 8.4). The look for missing regions and the
  clock check that the wake leaves out run on the main thread through
  `scada_tag_status`, which its look for `scada-tagd` (10, D-327) calls once
  a second; TD 8.4 requires that once a second. The allocation test runs
  with the clock check kept due and reads 0, and the trace (conformance
  test 29) requires the futex wake between sleeps and allows nothing else
  new.

In a Modbus worker (normal scheduler) `encode`, `frame_state` and `decode`
are still `SCADA_RT`: they run in any later real-time worker unchanged, and
the allocation test runs on the test protocol's worker too.

### 2.6 Channel watchdog

The heartbeat is per process (TD 10.1). A worker that stalls while the main
thread beats would leave its tags with their last values and real age,
never OWNER_DOWN (#116, comment point 1). Decision D-84:

- Each worker increments a progress counter (an atomic in process memory)
  at every transaction boundary and at every wake of its wait. Every wait
  of a worker, idle or not, is capped at a third of its stall limit, so
  that an idle channel (a poll group of 60 s) always moves its counter.
- The stall limit of a channel is three times the longest single wait the
  worker can be in: the largest request deadline of its devices (7.1), or
  `connect_timeout`, whichever is longer, and at least 1 s. A connect in
  progress is a wait like any other.
- The main thread checks every counter at each heartbeat. A counter that
  has not moved for the stall limit is a stall.
- On a stall the main thread logs it (11.3, with the channel name; this one
  record is also sent directly, non-blocking, so that it survives the exit), stops
  the command thread and the other workers at their next boundary (bounded
  by their request deadlines, at most 1 s beyond), stops both
  `scada_tag_heartbeat` and the service manager's watchdog notification,
  and ends the process with `std::_Exit` and a distinct exit status (coding
  standard 7, D-59). It never kills or cancels a thread. The service
  manager restarts the process.

**Ruled by the product owner on 2026-11-23 (O-3).** One stalled channel
restarts every channel of its protocol: only the stalled thread may write
its tags, so the process must end for them to read OWNER_DOWN. With 300
Modbus devices in one process, one hung serial adapter sets every Modbus
tag OWNER_DOWN and ends every selection and refresh; a stall that repeats
runs the unit into the restart limit of reference 14.4, after which no
Modbus device is polled. The real fix is per-owner liveness (#116). Room:
a channel key that puts channels in separate processes of one protocol
(`drv-<protocol>-<group>`), CS reserved.

### 2.7 Session protocols and report-driven protocols (room)

Phase 9 protocols built on a third-party stack own their transport and may
own threads (OPC UA, IEC 61850 MMS). They implement a second interface,
`SessionProtocol`, with the shape below; no phase 2 code implements it.
Decision D-82.

- The worker is an event loop over the session's descriptors and timers,
  the order queue's eventfd and the next scheduled activity. It calls the
  protocol's `on_ready`, `run_activity` and `start_write`, none of which
  blocks.
- A stack with its own threads runs them as protocol helper threads. A
  helper never writes tags. It hands samples to the worker through one
  bounded single-producer queue per helper thread
  (`Channel::remote_sink(helper_index)`), and signals the worker's
  eventfd. A full sample queue drops the samples and counts them
  (`samples_dropped`), and the framework treats the drop as a buffer
  overflow (5.7). Write completions go through reserved slots, one per
  pending order, which can never be dropped.
- A write completes through a `CompletionToken` passed by value (the order
  slot and its sequence number). The framework honours exactly one
  completion per token; a completion for a slot that has moved on (the
  order timed out, the generation retired) is discarded and counted. No
  reference to a framework object outlives the call that passed it.
- IEC 104 and DNP3 need either this interface or the channel-level frame
  form described as room in 2.2.

### 2.8 Capabilities

Static facts the framework schedules and checks by. Each has a default, so
a phase 2 protocol sets only what applies.

| Fact | Per | Values | Default | Used in |
| --- | --- | --- | --- | --- |
| `max_read_units`, `max_write_units` | Device | Count of protocol units in one request | The protocol's limit | 6.3 |
| `max_frame_bytes` | Device | Largest legal answer | Protocol limit (Modbus TCP 260, RTU 256) | 7.1 |
| `max_decoded_text_bytes` | Device | Bytes of decoded text one answer may give its STRING VALUE samples, an empty string counting as one; at most 1 MiB | `max_frame_bytes` | 5.1 |
| `select` | Point | `gateway`, `native` | `gateway` | 8.6 |
| `native_select_window` | Point with native select | Duration | None | 8.6 |
| `write_completion` | Point | `immediate`, `two_phase` | `immediate` | 8.8 |
| `writable_shape` | Point | Whether the point's raw shape can be written (8.4) | From the binding | 8.4 |
| `acquisition` | Point | `poll`, `report` | `poll` | 6.1 |
| `activities` | Device | Kinds with default periods | None | 6.1 |
| `time_sync` | Device | None, or the clock forms the protocol can set | None | 6.8 |

## 3. Object model

### 3.1 Objects

| Object | What it is | Built | Replaced or destroyed | Owned by |
| --- | --- | --- | --- | --- |
| `Driver` | The process's framework instance and its protocol | Process start | Process exit | `main` |
| `CompiledConfig` | Every compiled channel, device, point, poll group and output of one configuration version | `configure`, on the main thread | By the next one at reload (12); the old one destroyed on the main thread | `Driver` |
| `Channel` | One connection or port and its worker; run-time: the connection, `ChannelState` (the transaction counter, reset at each connect), the run of 7.3 | At start, by name | Kept across a reload (3.2); removed when a reload removes the channel; exit | `Driver` |
| `Device` | One addressable device on a channel; run-time: its state, demotion count, identity result, `DeviceState` | At start, by name | Kept across a reload; removed with its device; exit | Its `Channel` |
| `Point` | One configured signal of a device, bound to one tag (or none, for a point that only feeds others); run-time: STALE timer, a counter's previous value | At start, by name | Kept across a reload; removed with its point; exit | Its `Device` |
| `PollGroup`, `Request` | A period and priority with its points; the planned requests | `plan` | Reload | Its `Channel`, its `Device` |
| `Output` | The write side of a point (section 8) | With its point | Reload | Its `Point`; read by the command thread (3.2) |

- A protocol's compiled form of a device or point derives from a framework
  base class with a virtual destructor (`ProtocolData`), held by the
  framework object in a `std::unique_ptr`, and is part of the
  `CompiledConfig` (swapped at reload). Its mutable part (`DeviceState`: a
  session flag, room for later protocols) is a run-time object of the
  device, written only by the channel's worker; the transaction counter is
  in `ChannelState`, per connection.
- The compiled form of each object (its configuration) is in the
  `CompiledConfig`; the run-time object refers to the compiled form of the
  current configuration (3.2).
- A protocol keeps no pointer or reference to a framework object beyond the
  call that passed it.

### 3.2 Configuration in use, and its replacement

- The worker and the command thread each read the configuration through an
  atomic pointer to the current `CompiledConfig`, loaded with acquire at
  each boundary (worker) and at each request (command thread).
- A reload builds a new `CompiledConfig` aside on the main thread (12). The
  main thread publishes it with a release store; each worker and the
  command thread take it at their next boundary and acknowledge with an
  epoch counter. When all have acknowledged, the main thread destroys the
  old one. No real-time or worker thread ever frees configuration memory.
- Only the compiled objects (`CompiledConfig` and what it holds) are
  swapped. The run-time objects are kept across a reload, matched by name:
  the connection and its `ChannelState`, the worker thread (the tag owner),
  each device's state, demotion count, `DeviceState`, STALE timers and a
  counter's previous value, and every diagnostic counter. A device or
  channel that a reload removes or changes as section 12 says has its
  run-time object reset as that row says.

### 3.3 One point is not one address

The model allows (survey D-1): one read delivering many points; one point
from several protocol units in a stated order, possibly not adjacent; a
point with companions (an exponent, a status, a time source, 5.5); several
bit or field points from one word; one command writing an ordered list of
protocol writes (8.5).

### 3.4 Devices on a channel

- Several devices share one channel, each with its own timeout, retries,
  demotion state and diagnostics. The worker serialises their requests: a
  timeout of one device delays the others by one request at most (survey
  D-3); a request that keeps failing takes at most its share of the line
  (6.2 step 3b).
- A lost connection fails every device of the channel at once (7.3).
- **Ruled by the product owner on 2026-11-23 (X-3).** Main and backup
  connections: a channel owns a list of endpoints, one active (room; phase 2
  one endpoint). A device stays under one channel.
- **Ruled by the product owner on 2026-11-23 (X-4).** A device has a default
  unit id; a point's address may name another (one device answering on
  several unit ids); several devices may share a unit id when their points
  do not overlap (slices of one gateway unit). The overlap rule of reference
  12.5 then applies to (unit id, table, register) (CS). Devices that share a
  unit id also share its failure count (7.4).
- **Ruled by the product owner on 2026-11-23 (X-2).** Channel `role: connect |
  listen` (CS); phase 2 `connect` only. Every driver stays client or master
  (reference 6.4).
- Other masters may share a device. The framework takes the feedback tag as
  the truth and never assumes it is the only writer (8.11).
- One owner per channel caps a unit at 1,023 channel owners (TD 14). Room:
  several connections per worker, for sites of many single-connection TCP
  devices.

### 3.5 Device state

Published as `sys.dev.<device>.state` (INT64):

| Value | State | Meaning | Tags of the device |
| --- | --- | --- | --- |
| 0 | `DISABLED` | Disabled in configuration (CS) | Exist; points BAD with NOT_INIT; nothing is sent |
| 1 | `CONNECTING` | Channel not connected, or the connection was refused | BAD, COMM_FAIL after the first failed attempt, NOT_INIT before |
| 2 | `INITIALISING` | Connected; identity check, session steps (room) or `startup_grace` running | Kept; BAD with NOT_INIT if never read |
| 3 | `RUNNING` | Polled | From samples (5) |
| 4 | `DEMOTED` | Failures reached `demote_after` (7.4) | BAD, COMM_FAIL |
| 5 | `MISMATCH` | Identity check failed with `on_mismatch: refuse` (3.6) | BAD, no COMM_FAIL; writes refused |
| 6 | `REFUSING` | Answers on an open connection that refuse service (a whole-answer `DEVICE_INVALID` marked `REJECTED_MODE`, 2.2): a server function off, a device not started (annex A: exception 04 on every request of a full poll period: the longest period of the channel's poll groups, not of the device's own points, as for the restart grace). Probed at `backoff`; recovers through `INITIALISING` (7.4). A gateway with no route to its unit is `COMM_FAIL` and demotes that unit (annex A) | BAD, no COMM_FAIL |
| 4 | `DEMOTED`, local channel (13; 0.36) | A HAL call of an open local channel failed: `read_inputs` (from 107-c2b also `write_outputs`). Every device the channel serves at once, at most one change per scan. RUNNING again after 10 OK `read_inputs` calls in a row; a failed call starts the count again (D-344). No `demote_after`, identity check or grace, so no INITIALISING | BAD, COMM_FAIL |
| 1 | `CONNECTING`, local channel gone (13.5; 0.37, 0.42) | The device of an open local channel went away (a HAL call answered GONE; until 0.42 `read_inputs` on a channel without outputs): every device the channel serves, until the channel is open again, then RUNNING (D-346, D-351) | BAD, 5.2's ABSENT, no COMM_FAIL |

Only the framework changes the state; the worker publishes it in the tag
and in an atomic the command thread reads (2.4). The scan of local I/O
publishes each change at once, with a new epoch: when the state gets worse
the atomic first, then the tag; when it becomes RUNNING the tag first, then
the atomic (0.36; D-344). A refused TCP connection
is `CONNECTING` with COMM_FAIL and is counted apart
(`sys.drv.<channel>.refused_connects`): a rebooting device refuses
connections too, and its tags must keep COMM_FAIL.

### 3.6 Identity

- Configured identity (CS 4.8): points or protocol identity objects with an
  expected value, list, range or pattern, and `on_mismatch` (CS default).
- The framework reads the identity points after every connect and after a
  detected device restart (7.6), compares, publishes
  `sys.dev.<device>.identity` (STRING) and `sys.dev.<device>.identity_ok`
  (BOOL), and on a mismatch with `refuse` sets `MISMATCH`.
- A `pattern` is the pattern form of CS (linear matching time, no general
  regular expression): the text compared comes from the device.
- An answer to an identity read that refuses service (2.2) is no verdict:
  the identity is not read yet, the device stays `INITIALISING` and is not
  `MISMATCH`. Such answers count toward `REFUSING` as any other (7.4).
- An answered identity read empties the unit's failure count (7.4); it makes
  no device `RUNNING` and resets no probe back-off (#136 c34.4; D-147). A
  failed one counts toward demotion as a poll's does.
- `MISMATCH` is left by a reload of the device or a later check that
  matches. A device in `MISMATCH` answers every write REJECTED with
  `CONFIG_MISMATCH` and is read only for its identity points, at
  `backoff`.

Phase 2.

## 4. Point addressing

- A point has common keys (CS 4.7), processed by the framework, and one
  protocol key, `address`, opaque to the framework. Channels and devices
  have framework keys and protocol keys side by side (CS 4.6); in this
  contract the protocol part is the **binding**.
- **Ruled by the product owner on 2026-11-23 (X-8).** Both contracts take
  option (b) for phase 2: a template carries one `protocol:` and may
  `extends:` a protocol-free base (CS 4.1). Option (a), one template with a
  binding per protocol, is room. The driver side is the same under both.
- The protocol receives each binding as a typed configuration tree that
  carries file and line for every value.
- `configure` checks every field against the protocol's limits and refuses
  with a located CS code (CF-650 to CF-699, listed per protocol in CS); it never falls back to a default the
  configuration did not give. It reports each point's companions and the
  raw units it reads.
- The same `configure` runs in `scada-conf` at validation and in the driver
  when it loads its configuration (17, B-12), so the two cannot disagree.
- A symbolic address that needs the device compiles to "unresolved"; a
  resolution step after connect is room (survey D-6). An unresolved point
  is `ABSENT` (5.2).

## 5. Samples and quality

### 5.1 Raw samples and the processing after decode

`decode` delivers **raw samples** to the `SampleSink`. A raw sample names a
point and carries:

- one outcome (5.2);
- the raw pattern: the value's bits after the binding's byte order, word
  order and parts are applied, before any numeric interpretation, up to 64
  bits (CS 4.7, annex A); and the raw number the protocol read from it with
  the binding's raw type, or a byte string for a string point;
- an optional device time (5.8);
- an optional protocol status code (`int32`);
- room: a cause and a replay mark (5.9).

Bit and field extraction named in the `address` (`bit`, `field`) is part of
the protocol's decode. Everything after decode is the framework's, in this
order (CS owns the keys):

1. **Invalid markers** (`invalid_values`, CS 4.7) on the raw pattern. A
   marker of an integer raw type is the pattern of the raw width; a
   negative decimal marker is its two's complement in that width; a float
   marker is an exact pattern or "any NaN". The match applies its
   `on_invalid` action.
2. **Non-finite values.** A float raw value that is NaN or infinite and
   matched no marker is written BAD with OUT_OF_RANGE (CS 4.7) and counted
   (`sys.dev.<device>.invalid`). A non-finite value is never written GOOD.
3. **Exponent** (`exponent_from`): the companion's integer e, checked
   against its range (CS); a value outside it gives BAD. For e ≥ 0 the
   value is multiplied by 10^e; for e < 0 it is divided by the exact
   binary64 value of 10^|e| (exact up to 10^22; CS bounds e). Exponent
   before scale.
4. **Scale** (`scale`): `raw x gain + offset`, or `raw / divide_by + offset`.
   - With an integer gain and offset the tag is INT64 or UINT64 (CS 4.7),
     and the arithmetic is checked: CS refuses a configuration whose raw
     range times the gain cannot fit; a result that still does not fit
     (an offset at the edge) gives BAD with OVERFLOW.
   - Otherwise the tag is FLOAT64, and the computation is in binary64 with
     floating-point contraction off (decision D-98), so that both
     architectures give the same bits.
   - **Clamp, then filter** (0.66, D-412): an analog rule, which only a
     local protocol's `configure` sets (`io`, CS B.2), conditions the
     scaled FLOAT64 value; a frame protocol's points have none.
     - The value is clamped to `[min, max]`. A sample clamped is UNCERTAIN
       with OUT_OF_RANGE; the mark is the current sample's, so the next
       sample inside the bounds is GOOD. `raw_range` stays the rule that
       makes an invalid raw value BAD (5.3).
     - Then the first-order filter of time constant τ, by backward Euler:
       `y = y' + (x − y') · dt / (τ + dt)`, with `dt` the receive time
       (monotonic, 5.8) since the sample the filter last took, converted
       once from integer nanoseconds. Its effective time constant differs
       slightly from τ when `dt` is comparable to τ. A sample at the same
       or an earlier time leaves `y`. τ = 0 gives `y = x`. The output is
       bounded to `[min, max]` again, with no flag, against rounding.
     - The first valid sample is the filter's value; a BAD sample (an
       outcome, a marker, `raw_range`, a rule, an output that is not
       finite, which is BAD with OVERFLOW) unseeds it, so the next valid
       sample seeds it again. A held value (`keep_last`, DEVICE_INVALID, a
       substitute) neither feeds nor unseeds it; one that turns BAD past
       `max_age`, by the next answer or by the boundary check (7.5),
       unseeds it, as does a point withheld. The state starts again at
       a reopen (13.5) and with each generation's points.
     - The conditioned value is the tag's, and what other points' rules
       read (5.5). The stage is real-time: no allocation, no system call.
5. **Bits, enumerations, double points, counters** (5.4, 5.6).
6. **Quality** from the outcome, `quality_from`, health rules and
   `raw_range` (5.2, 5.5).
7. **Time** (5.8).
8. **The write**, one `scada_tag_write` per sample. Several samples of one
   point in one delivery are written one by one, in the order given, so
   the change ring, alarms and the historian see each (survey D-11).

The bounds of the sink are set at configure from the plan: a delivery never
grows a container.

**Where a STRING sample's bytes may point.** A STRING sample's bytes lie
inside the frame of its answer or inside the used part of the channel's
text buffer (2.2). Before processing, the framework checks each STRING
VALUE sample's span against both, with `std::less` on the bounds, so no
comparison of unrelated pointers is undefined. A sample outside both (a
protocol pointing into its own or freed memory) is DEVICE_INVALID, BAD with
OUT_OF_RANGE, and counted in `sys.dev.<device>.invalid`.

The bytes of the STRING VALUE samples of one answer, summed, with an empty
string counting as one byte, are at most the device's decoded-text bound.
A device declares the bound in its capabilities at `configure` (2.8). It
defaults to `max_frame_bytes` and is at most 1 MiB. A device whose
declared bound exceeds 1 MiB is refused when its channel starts, and a live
reload that brings one is refused. Samples are counted in order. The sample that would pass the
bound, and every later STRING VALUE sample of that answer, is written BAD
with OUT_OF_RANGE (5.2) and counted (`sys.dev.<device>.invalid`). The device's
other samples are written as usual, and the answer does not count as
BROKEN. The count is the device's own; its log record is written once per
device (11.3), outside the real-time step (D-238).

The text of an answer's STRING VALUE samples counts toward its own device's
decoded-text bound by the rule above, an empty string counting as one byte,
whether its bytes are in the frame or in the buffer. Each device is held to
its own bound by this running sum, although the buffer is sized to the
channel's largest. The sample that would pass the bound, and every later
STRING VALUE sample of that answer, is DEVICE_INVALID, BAD with
OUT_OF_RANGE. The answer is not BROKEN.

**The kind of a sample.** A VALUE sample's raw number has a kind: bool,
signed, unsigned, float, string or time. The point's raw type (CS 4.7,
annex A) fixes the kind its samples have. A VALUE sample of another kind
is a protocol fault and is never converted by its own kind. It is written
BAD with OUT_OF_RANGE, the value kept, as for rules the compile step
refuses: no marker, exponent, scale, hold or companion applies, and the
time is the receive time with LOCAL_TIME (5.8). It is counted
(`sys.dev.<device>.invalid`). The check is one comparison inside the
real-time processing. The log record is written once per device (11.3),
outside the real-time step (D-376). Only the kind is compared: a sample of
the right kind and another width is converted as before.

Golden vectors (conformance test 5) fix this arithmetic: raw bytes plus a
binding give value bits, quality and flags, bit-identical on both
architectures. Each vector names the point's raw type (`raw_type=`), and
vectors of a sample of another kind fix its refusal (D-376). The vectors
are shared by #104, #105 and the simulators.

### 5.2 Outcomes

| # | Outcome | Meaning | Quality | Flags | Demotion |
| --- | --- | --- | --- | --- | --- |
| 1 | `VALUE` | The device answered with a value | GOOD, unless steps 1, 2 or 6 of 5.1 lower it | As those steps give | Clears the failure count |
| 2 | `NO_VALUE` | The device answered, but with a "no value" marker | BAD | The marker's flags | No |
| 3 | `ABSENT` | The point is not on this device: the device refused the address, or it is unresolved | BAD | NOT_INIT if never read | No |
| 4 | `DEVICE_INVALID` | The device reported the value invalid: a status, a validity bit, a health rule | BAD or UNCERTAIN by the mapping | The mapping's flags: BLOCKED (out of service), TEST (test or simulation), OUT_OF_RANGE, OVERFLOW | No |
| 5 | `COMM_FAIL` | No usable answer: timeout, broken frame, lost connection, a gateway that cannot reach its device | BAD | COMM_FAIL | Counts (7.4) |

- A tag whose sample is not `VALUE` keeps its last value, or 0 if it never
  had one. A consumer must not act on the value of a BAD tag; the one
  exception is the mode check of 8.2 (O-2).
- An `ABSENT` point is counted in `sys.dev.<device>.points_absent`, logged
  once per connection in a summary (11.3), and requested again only at
  `backoff`.
- SUBSTITUTED (TD 1.1, section 6) marks a value not from the source: one
  entered by a person, one substituted by configuration, or one the device
  reports as forced. A driver sets it for one source only: the `substitute`
  action of `on_invalid` or of an invalid marker (CS 4.7), which writes the
  configured value UNCERTAIN with SUBSTITUTED (R-6). The flag stays with
  that value:
  - Every later write that keeps the substitute value carries the flag,
    with that write's own quality and flags: after `COMM_FAIL`, `ABSENT`
    and `NO_VALUE`, after a stale check, in the writes of 9.1, and after a
    restart that seeds the stored value. The next value read from the
    device ends it.
  - It does not pass to a dependent point: a companion (5.5,
    `quality_from`, `exponent_from`, `health`) passes its other flags,
    never SUBSTITUTED, because the flag describes the companion's value.
  No other part of the configuration gives it: the flags of an invalid
  marker and of a `quality_from` map are OUT_OF_RANGE, OVERFLOW, BLOCKED and
  TEST (CS 4.7). A value the device reports as forced is room only, until a
  protocol carries a value with a mark (#136 c27; D-370: no phase 2
  protocol reports one): a `NO_VALUE` answer
  (row 2) and a `DEVICE_INVALID` answer (row 4) carry no value of the
  device's, so the flag would land on a kept value the device did not give.
  A consumer tells an operator's entry from the other two by the journal
  record of the entry, not by the flag. HMI text says "substituted", never
  "entered by an operator".
- `on_invalid: keep_last` (CS 4.7) is not SUBSTITUTED: the last value is
  kept with UNCERTAIN and STALE, and after the point's `max_age` (required
  with `keep_last`, CF-640) the tag goes BAD, so that a regulator does not run on a frozen measurement for as
  long as a sensor sends its marker.

What does not fit the frozen tag database, and how it is carried:

| Detail | Carried as |
| --- | --- |
| Protocol quality detail without a flag | Folded into GOOD, UNCERTAIN or BAD; a raw-quality companion tag (UINT64) is room (#119) |
| "Not on this variant" | No tag where configuration knows it (`when`, `disable`, CS); otherwise `ABSENT` |
| A device that reports itself disabled, failed or in local mode | `DEVICE_INVALID`, BAD, no COMM_FAIL, plus the device's health points. A device disabled by configuration is written BAD with NOT_INIT (3.5, 12) |
| Configuration or permission fault | `REFUSING` (3.5) and `sys.dev.<device>.last_status` |
| Strings over 250 bytes | Truncated to 250 bytes at a UTF-8 boundary, with OVERFLOW |

### 5.3 Invalid markers and raw range

As step 1 of 5.1, with the keys and actions of CS 4.7 (`invalid_values`,
`on_invalid`, `raw_range`). The flags each action sets are CS's.

### 5.4 Tag types

- Raw integers with an integer gain and offset stay INT64 or UINT64;
  anything else is FLOAT64 (5.1, step 4).
- Bits are BOOL; enumerations INT64 with the table of CS.
- **Double points** are INT64 with one coding for every driver: 0
  intermediate, 1 open or off, 2 closed or on, 3 bad state. Value 3 is
  written as 3 with BAD (so the HMI shows "faulty", not "no data"); 0 stays
  GOOD. The address shapes (two bits, three bits, two coils, a 2-bit field,
  an integer) are CS's; the protocol maps them onto this coding.
- Device times are INT64 nanoseconds UTC.
- **Counters** (`kind: counter`, CS 5.3). The tag holds the device's counter
  value, scaled; never a total continued across wraps or restarts (no
  durable state in phase 2). A value at `limit` with `at_limit: saturate`
  sets OVERFLOW. Under `at_limit: wrap` a decrease from at least `limit`/2
  to below `limit`/2 is a wrap: the restarted value is written with no flag.
  Any other decrease applies `on_decrease` (CS): `accept` writes it; `hold`
  keeps the previous value with UNCERTAIN until the counter passes it;
  `reset` writes it and counts a reset.
- Strings are STRING tags, at most 250 bytes (TD 7). `scada_tag_write_string`
  is not RT-safe (TD 13): no STRING point on a real-time thread.

### 5.5 Companions and health

- A point may depend on companions (CS 4.7): an exponent, a status word or
  validity bit, a time source. The planner reads a point and its companions
  in one poll of one poll group, back to back with no other request to that
  device between them (one request when they fit in one). A companion that
  one of the point's rules reads, with any outcome but `VALUE`, makes the
  dependent sample BAD with that outcome's flags (#136 c12.3; D-131). A companion's SUBSTITUTED never passes (5.2).
- `quality_from` maps a companion's bit, field or value to a point's
  quality; a device `health` rule applies to all or a named group and states
  whether it sets COMM_FAIL (CS 4.9). The health point is in the same poll
  group as the points it governs (CF-612); a health point that is itself
  BAD makes them BAD (CS 4.9).

**Text in a chain.** The engine holds a chain's samples across several
answers. The frame and the text buffer are valid for one answer only, so at
the end of each answer of a chain, before the next request, the framework
copies the bytes of that answer's held STRING samples into the device's
chain text room and points them there. The room holds the device's
decoded-text bound once per request of its longest chain. It is allocated
with the engine and never in a step. A held STRING sample that does not fit
the room makes the chain overflow, which publishes none of it (P9, counted
in `chain_overflows`).

Phase 2.

### 5.6 Bits, fields and change latches

- One raw unit may deliver several bit or field points; only named bits
  create tags. The numbering is CS's `bit_order`, which has no default and is required wherever a bit or field is used.
- A change latch (a bit that records "changed since last read", cleared on
  read) is its own BOOL tag, read like any bit of a `side_effect` range
  (6.6). The framework never synthesises an on-then-off event from a latch
  and a state that has returned: the time of such an event would be
  invented. Decision D-87.

### 5.7 Lost events

A protocol that learns that the device dropped events, or that its own
buffer overflowed, reports it through the sink (`events_lost`). The
framework counts it, logs it and runs the device's integrity read. Room;
phase 2 Modbus has no event buffers.

### 5.8 Time of a sample

| Case | `source_time_ns` | Flags |
| --- | --- | --- |
| No device time (every polled Modbus point without a time companion) | The receive time of the answer | LOCAL_TIME |
| Device time from a companion (CS `source_time_from`, `epoch`, `datetime`), `device_time.trust: synced` | The device time, converted to UTC | None |
| The same with `trust: unknown` (the CS default), or a local time in the repeated hour at the end of daylight saving time, or in the skipped hour | Converted; the repeated hour takes the earlier offset; the skipped hour is moved forward by the gap | TIME_UNCERTAIN |
| An event whose device gave no time, stamped by the driver | The receive time | LOCAL_TIME |
| The unit's own clock is not synchronised (reference 14.4) | As above | TIME_UNCERTAIN added (room: the time service's tag, phase 7) |

- Driver-stamped event time is marked LOCAL_TIME: that is the flag's
  meaning in TD 6 ("`source_time_ns` was set by the owner, not a device").
  TIME_UNCERTAIN keeps one meaning: a clock that may be wrong. Decision
  D-86 (R-1).
- Device times from companions are phase 2. Event records and their device
  times are room (annex A).
- A polled value read again unchanged is a fresh sample: it refreshes the
  age and clears STALE.

### 5.9 Replayed events and cause (room)

**Ruled by the product owner on 2026-11-23 (X-6): deferred.** Phase 2 has no
protocol that replays events. The raw sample keeps room for a cause and a
replay mark (5.1). The choice is deferred to the historian contract (phase
3) and the alarm contract (phase 7). Decision D-88. The options and what
they cost:

| Option | What consumers see | Cost |
| --- | --- | --- |
| (a) Write each replayed event to its tag in device-time order, interrogation last; add STALE to replayed samples | A tag's `source_time_ns` may go backwards; a control block sees STALE and applies its bad-or-stale behaviour, so an old trip drives no logic | If the alarm engine raises no alarm from a STALE sample, a trip that happened during the outage raises none either: hidden. If it does, an old trip raises an alarm late, with its source time |
| (a') As (a) without STALE | An old trip is in the live tag for at least one control cycle | A replayed trip can drive logic once |
| (b) Mark replayed samples for the historian only; the live tag only when newer | The live tag never goes back in time | Needs a path to the historian that bypasses the tag, or a quality bit: a new path or a layout version |
| (c) As (a), plus a per-device `replaying` tag that brackets the replay in ring order | Alarms and the journal process the bracketed changes as past events | A tag per device; consumers must follow the bracket |

Ruled on 2026-11-23: deferred, as drafted.

## 6. Scheduling

### 6.1 Poll groups and activities

- A channel has poll groups with a period and a priority (CS 4.6). A point
  is in one poll group, or in none (`access: wo`, a report-only point).
- Room: activities a protocol registers per device (integrity and class
  polls, record readers, time sync, session steps), scheduled by the
  framework like poll groups.

### 6.2 Order of service

At each transaction boundary the worker chooses the next request:

1. The next step of an order in progress (a list of writes, select then
   operate) when its sequence is exclusive (6.6).
2. A new order (write, select, operate, cancel, `READ_NOW`), in arrival
   order, when the device's write spacing allows (6.4).
3. A due poll request, in two classes (ruled by the product owner on
   2026-12-12, #147; D-283). A planned read request is *failing* once
   7.4 counts a failure for it, after its retries, until a valid answer
   to it (busy included) or a probe that its device answers. A retry
   stays in its request's class. Busy, `NO_VALUE`, `ABSENT`, refusals of
   service and failures within `startup_grace` never make a request
   failing; neither does a time-out that loses the connection (7.3).
   - **3a. Answering requests**: the next request of a due poll group, by
     priority, then by due time, when the device's request spacing
     allows. A failing request at the head of its group's cycle is passed
     over: it waits in 3b, and the device's other requests go on. A chain
     of companions in progress goes on whole, failing parts included
     (5.5).
   - **3b. Failing requests**, round robin, the oldest last attempt
     first, whatever their group or priority, when the device's request
     spacing allows; ahead of them, orders to a failing target (8.13.4).
     One goes when nothing in 3a can be sent, or once `R` times its own
     timeout has passed since the last failing attempt ended, with `R` =
     4, a contract constant. While 3a keeps the line busy, the failing
     requests get at most and at least 1/(1 + `R`) of it, at most one
     failing attempt in flight.

   Bounds, with `T` the largest timeout of a failing request and `q` the
   quiet time (7.2; 0 on TCP): an answering request is sent within its due
   time plus the requests ahead of it in 3a times (1 + 1/`R`), plus `T` and
   `q`. A failing request is attempted within the sum, over the failing
   requests, of each one's timeout and `q`, times (1 + `R`), plus the orders
   and chains ahead of it (about 250 s for 50 failing units of 250 at 38,400
   bit/s with the defaults). This holds a live unit's request too once all
   its attempts were lost: a unit losing 20 % of its frames among 50 dead
   stays COMM_FAIL up to 115 s (101 s before). Until each failing request
   has had its first counted failure it is in 3a: after a common death of
   `D` units, a live unit's gap is at most its period plus `D` x (1 +
   `retries`) x (`timeout` + `q`) x (1 + 1/`R`) (about 189 s for 50 of 250
   units at 38,400 bit/s with the defaults; 65 s measured, 103 s before),
   and once they are all failing it is its period plus its share's wait (2.6
   s measured). The cost: dead units are demoted later (all 50 at 864 s, 467
   s before); the probe and recovery bounds (7.4) are unchanged. A site
   bounds the first round with `max_age` on every point that matters, a
   `timeout` near the line's real latency, and fewer units per line.

   On a channel that cannot serve all its groups (configuration schemas
   CW-606, CW-608), groups are served by priority: a lower-priority group
   can wait many times its period (2.9 to 8.8 periods in one measured case,
   D-338), its achieved period shows it (`period.<group>`, 11.1), and its
   points go STALE at their `max_age` (#136 c80; D-136).
4. A keep-alive request (6.5).
5. A probe of a demoted device, within the probe budget (7.4). A probe past
   its floor goes after steps 1 and 2 and ahead of step 3 (7.4; D-138, N1).

When nothing is allowed yet the worker waits for the earliest of: the next
spacing end, the next due time, an order (its eventfd), the connection
becoming readable (7.3).

### 6.3 Block planning

- Rules (CS `read:`, annex A.4): the largest request (`max_registers`, at most
  `max_read_units`), the largest gap the plan may read across (`max_gap`),
  and ranges per table and unit id: `no_read` (never touched),
  `atomic` (always in one request), `exclusive` (read alone, by one poll
  group), `side_effect` (6.6).
- The plan never splits a multi-unit value, never separates a point from
  its companions (5.5), never merges across tables, unit ids or address
  spaces. What a bridged gap returns is never decoded.
- Each planned request carries its split form. When the device refuses the
  whole request as an illegal address (annex A), the framework uses the
  split form once: the points refused again are `ABSENT`; the rest keep the
  split plan until reconnect.
- The plan is published (`sys.dev.<device>.requests_per_scan`, the requests
  of one period of every poll group of the device) and logged at configure.

Phase 2.

### 6.4 Pacing

- Per device and channel: `min_request_interval`, `min_write_interval` and
  `max_values_per_request` (CS 4.6). The worker never sends two requests to
  one device, or two writes through one channel, closer than its interval.
  "Writes first" keeps the write interval.
- A device paced at 10 s does not delay its neighbours: the worker serves
  other devices while one waits.
- The framework publishes the achieved period per poll group
  (`sys.drv.<channel>.period.<group>`, ms) and `sys.dev.<device>.pacing_limited`.
- **Ruled by the product owner on 2026-11-23 (X-13).** An unservable poll
  group is a warning (CS code), not an error: the runtime comparison of
  measured and configured periods already alarms (reference 7.5). CS owns
  the severity.

### 6.5 Keep-alive

A device with `keepalive` (a device or template key, CS 4.6) that has sent
no request for that
period gets one: the keep-alive request of its plan, which `plan` picks
outside every `side_effect`, `exclusive` and `no_read` range. It is a
protocol request; TCP keep-alive probes are not used in its place (a device
that counts protocol requests for its idle timer ignores them). Phase 2.

The keep-alive request (#136 D-8; D-135 E1, D-383):

- It is the shortest planned request outside every `side_effect`,
  `exclusive` and `no_read` range and outside every chain (6.6), so that
  it never reads a value without its companion. It is never a request of
  a chain.
- When every planned request is in a chain or reads such a range, it is a
  request of its own: the shortest part of a chain whose clusters are whole
  and that reads no side effect.
- Otherwise the device has none, and no keep-alive is sent to it. The
  framework's compile names such a device when `keepalive` is on with
  CW-641 (17.1), at stage 7; not for a disabled device. In `IDENTITY` (3.6)
  the device's identity request keeps it alive; once `RUNNING`, nothing
  does.

### 6.6 Side effects and exclusive sequences

- A `side_effect` range (CS `read:`: a read clears flags, moves a pointer or
  restarts a statistic) is read once per poll of its poll group. Every point
  decoded from it, a value, a status word that qualifies other points, a
  latch, is served from that one read, and must be in that poll group (CS).
  Merging it with other points of the same poll group is allowed.
- A request that touches a `side_effect` range is never retried, never sent
  by `READ_NOW`, keep-alive, identity or probe. A timeout on it loses that
  poll's flags; the next poll reads again.
- An `exclusive` range is read alone, by one poll group (record pointers).
- **The planning of side effects** (D-135 R4, D3; #136 D-6, D-384). The
  points that read one `side_effect` or `exclusive` range, with every point
  overlapping them, are read in one request: their span must fit
  `max_units` and `max_values`. A value and its companions (5.5) are one
  request when they fit; otherwise their requests are chained back to back,
  the request that reads a side effect last, so that the chain is complete
  once its side effect is read, and a chain may read at most one
  `side_effect` range. A device that breaks either rule cannot be planned
  (2.2: OUT_OF_RANGE, the protocol's code; CS A.6 for Modbus).
- An exclusive sequence (a list of writes, a select and operate) runs on one
  device with no other request to that device between its steps.
- A list of n writes keeps the unit's write interval between its writes
  (6.4: the largest of its devices' and the channel's `min_write_interval`),
  so it holds its unit and the unit's siblings for (n − 1) write intervals
  with no poll or keep-alive (D-136). The framework's compile warns, once a
  unit, at the output with the unit's longest list, when that hold exceeds
  the shortest period of a poll group the unit's enabled devices read, or
  their shortest `idle_timeout` or `keepalive` (CW-642, 17.1; #136 C-10,
  D-385). A warning only: nothing is refused and nothing sent changes.
- A second master on the same device can still break either. The framework
  cannot detect it.

### 6.7 Synchronous scan groups (room)

Reference 6.2's synchronous scan group (the driver signals the end of a
scan and a control task runs once per scan) needs a real-time driver
(2.5). Room in both contracts (CS reserves `scan_group`). The shape kept
for the later minor version: the worker writes a scan counter tag at the
end of each scan of the group, then notifies; a task waits on that owner's
change ring, not on the process's `cycle_seq`, which counts every notify of
every channel (TD 10; #116, point 4).

### 6.8 Time sync of devices (room)

**Ruled by the product owner on 2026-11-23 (X-12).** A framework activity per
device, default off, never while the unit's own clock is not synchronised.
CS reserves `time_sync`, `none` only in phase 2.

## 7. Transport and failure handling

### 7.1 Timeouts and the frame time

Decision D-96. CS 4.11 defines the key; this is the behaviour.

- A device's `timeout` is the time from the **end of the request on the
  wire** to the **first byte of the answer**. The end of the request is
  computed: the send time plus the request's frame time.
- **Two stages.** A request with no byte of its answer by end of request
  plus `timeout` has timed out. Once the first byte has arrived, the rest
  must arrive within the frame time of the longest answer the request
  allows (`EncodeResult.expected_max`) plus the margin; otherwise the answer
  is broken. On `rtu_over_tcp` the rest has the request's time-out
  (`timeout`, or `write_timeout` with its per-value part for a write)
  when that is longer: a gateway forwards the serial line's answer as it
  arrives, in pieces that can be further apart than the margin (D-372;
  0.50). `tcp` and serial lines keep the frame time plus the margin.
- **Frame time** at the channel's bit rate, with the bits of each character
  from its format: 1 start bit, the data bits, the parity bit if any, the
  stop bits. On TCP the frame time is 0.
- **Margin:** the larger of 3.5 character times and 20 ms. The floor covers
  the buffering of USB adapters, which deliver in slices of their latency
  timer; `response_ms` (11.1) includes it.
- Example: a read of 125 registers at 1,200 bit/s in 8E1 (11 bits a
  character) is 8 bytes out (73 ms) and 255 back (2.34 s). A silent device
  times out 73 ms plus `timeout` after the send; a device that answers gets
  2.34 s plus the margin after its first byte.
- On `rtu_over_tcp` the serial line behind the gateway is not seen: the
  user's `timeout` must cover the gateway's line time and forwarding (CS
  4.11), and covers the rest of the answer as above. The worker's stall
  limit (2.6) and a channel's stop budget (CF-645) count the same wait.
- CS warns (CW-608) when the requests of a poll group cannot fit its period
  at the channel's bit rate.
- A poll, keep-alive or identity read that times out, or on `rtu` and
  `rtu_over_tcp` one whose answer is broken, is retried up to `retries`
  times, within its poll group's turn (6.2 step 3a), or in 3b when the
  request is failing, unless it touches a `side_effect` range (6.6). A probe
  and a `READ_NOW` are never retried; nor is an exception answer, a
  gateway's included, nor any request once the connection is closed. On
  `tcp` a broken answer closes the connection (7.3). A write is never
  retried (8.9). (#136 D-12; D-140.)
- When the first attempt of a poll or a keep-alive times out, its points are
  BAD with COMM_FAIL at the latest one period of its poll group, or
  `retries` x `timeout` if longer, after that time-out, if its retries are
  not done by then; the retries go on, and an answer makes the points GOOD
  again (#136 c12.1; D-140, J2).
- The bytes accepted for one answer are bounded by `max_frame_bytes`; more
  bytes close the connection (a TCP channel) or discard input and wait the
  quiet time (a serial channel), and count as `COMM_FAIL`.

### 7.2 Serial lines

- The worker never drains the line and never toggles a modem line inside
  an exchange: user space cannot meet the RS-485 turnaround that way. It
  computes the end of transmission from the frame length and the bit rate.
  Direction control is the adapter's (`rs485.direction: auto`) or the
  kernel's RS-485 mode set once at open (CS reserves the `rs485` keys).
- The end of an answer is found by `frame_state` from the function code,
  the length field and the CRC, never from a gap: user space does not see
  1.5-character gaps (a UART delivers in bursts, a USB adapter in slices of
  its latency timer, which the framework asks to be low at open).
- The 3.5-character silence is kept as the least gap before the next
  request, measured from the last byte received.
- After a timeout or a broken answer the worker discards input and waits a
  quiet time (the 3.5-character silence, at least 20 ms) before the next
  request to any device on the line: a late answer has no transaction id on
  RTU and would otherwise be read as the answer to the next request.
- A complete, CRC-correct frame from another unit id than the request's is
  dropped, counted and logged (`driver-stale-frame`, 11.3), and the wait
  goes on to the deadline: a slow unit never fails a live one. A late
  answer from the same unit with the same shape cannot be told apart; the
  user's `timeout` must exceed the device's worst latency (7.3, "what
  remains").
- `frame_state` ends the wait as `BROKEN` as soon as the first bytes cannot
  start the expected answer (a wrong function code, a noise byte), so that
  one noise byte on a slow dead line does not cost the frame time of the
  longest answer.
- A frame is written to a serial port whole; a partial write cannot occur
  with frames of at most 256 bytes on a normal port, and is treated like a
  timeout if it does.
- The port is opened exclusively. A port that disappears (an error or end
  of file on read) is closed at once and reopened by its configured path
  (`device`, CS; it allows stable names such as `/dev/serial/by-id/...`), so that a
  replugged USB adapter is found again. Before close, pending output is
  flushed (`tcflush`), so that `close` does not wait.
- The port is opened non-blocking and without hardware flow control, so
  that neither a read nor a close can block on a line that is held off.
- A bit rate the port refuses is a connect error with its own diagnostic,
  never a silent nearest rate.
- **RS-485 direction control is not in phase 2** (R-13, ruled 2026-11-23): Modbus RTU works with adapters and boards that
  switch direction themselves, or whose kernel RS-485 mode is set at boot.
  At each open the driver reads the port's RS-485 settings (TIOCGRS485)
  and logs them (11.3, `driver-serial-rs485`; 0.27); it never sets them.
  A board with a plain UART and transceiver needs the reserved `rs485` keys
  of a later version.
- A pseudo-terminal has no bit rate, no parity errors and no RS-485 mode,
  and keeps no parity setting: tests against the RTU simulator on a
  pseudo-terminal use `parity: none` and check framing and gaps between
  requests only (#136 c17.4; D-141). Serial timing is checked on the target board (#41).

### 7.3 TCP connections

Decision D-95. **Review by a person** (command safety).
The rules on consecutive timeouts and on a close the driver makes itself
were ruled by the product owner on 2026-11-23 (R-15, R-17).

- **A write that times out closes the connection.** On `tcp` and
  `rtu_over_tcp`, a write whose deadline passes without a complete answer
  closes the connection abortively (`SO_LINGER` 0, so that unsent and
  unacknowledged bytes are discarded) before its result is posted. Without
  it the kernel retransmits the frame for minutes, and the device may
  operate long after the command was answered TIMEOUT and expired. TIMEOUT
  with `NO_RESPONSE` stays right: bytes already acknowledged cannot be
  recalled. A frame the kernel does not take whole (a partial send) closes
  the connection the same way.
- **A read that times out on a `side_effect` range** closes the connection
  too, abortively as a write does, on `tcp` and `rtu_over_tcp` (0.33,
  D-322): a late read would clear the device's flags with no one to receive
  them. Through a gateway the same holds: request bytes not yet taken can
  still reach the gateway and then the device. The other units behind the
  gateway see the reconnect, with their values, state and identity kept
  (below; conformance test 36). On a serial line (`rtu`) there is nothing
  to close. On every framing, a side-effect read that does not complete
  with a valid answer is not tried again (6.6), and its flags may be lost:
  a time-out after the request was sent whole (the device may have
  answered into the void), a broken answer (the device answered, so its
  flags are cleared), a gateway's answer that it forwarded the request and
  the unit did not answer (`TARGET_SILENT`, 0x0B on Modbus), or a close of
  the connection or port after the request was sent whole (0.78, D-386).
  Sent whole means `write` took every byte of the request; a close after
  a send taken in part, a send that failed, or a peer that had closed
  before the write is no loss. Each such loss is logged once, with the
  device and the range, in `driver-side-effect-lost` (11.3), under the
  per-device rate limit and the budget of 0.30. A broken answer closes
  nothing for the side effect: `tcp` closes for any broken frame (below),
  and `rtu_over_tcp` and `rtu` keep the connection or port (7.2); a
  `TARGET_SILENT` closes nothing either. A gateway's answer that it could
  not reach the unit (`UNREACHABLE`, 0x0A on Modbus) is a valid answer
  and no loss: the unit never got the request. Neither gateway answer is
  retried.
  Keep clear-on-read devices off plain serial lines where the flags matter
  (`docs/install.md`).
- **Consecutive read timeouts** (`tcp` only; R-15). The worker keeps one run
  per connection. A read request that times out after its retries (a planned
  read of a poll group or a keep-alive) adds one to the run and records its
  unit id; identity reads and `READ_NOW` neither add to the run nor reset
  it. A probe of a demoted or refusing device counts exactly where its
  time-out would: while no unit id is eligible (below), a probe that ends
  with no byte of an answer by its time-out adds one, and a probe answered,
  with data or by a gateway's exception, empties the run and is the
  connection's valid answer for the `reconnect` back-off (below); while some
  unit id is eligible, a probe neither adds to the run, nor empties it, nor
  counts for the back-off (D-375, which amends D-140 R10; 0.52). Any other
  valid answer from any unit (a poll's, a keep-alive's, a write's), an
  exception answer included, empties the run (#136 D-15). The **eligible**
  unit ids are those of the channel that have at least one device with at
  least one poll group in state `RUNNING`, or `INITIALISING` with no
  identity check pending (3.6): a device whose check is pending sends only
  identity reads, which add nothing to the run (#136 c34.3; D-147, S8). So
  on a `tcp` channel whose devices all have a check pending the run never
  loses the connection: their failed identity reads demote them (7.4), and a
  dead path ends by `TCP_USER_TIMEOUT`. After each addition, and before the
  timed-out device's own demotion count is applied, the connection is lost
  when the run holds at least `lost_after_timeouts` requests and its unit
  ids include every eligible unit id (with none eligible, the run's length
  alone decides; #136 D-10, D-139). A reconnect empties the run; a second
  close before any valid answer reconnects with the `reconnect` back-off,
  not at once. A unit polled rarely (a group of an hour) delays the
  detection; `TCP_USER_TIMEOUT` still ends a dead path. A channel whose
  every unit is demoted is closed after `lost_after_timeouts` of its probes
  time out (with one unit and the defaults about 70 s: the probes come 10 s,
  20 s and 40 s apart as the back-off doubles, 7.4; sooner with several
  units), so a gateway that accepts the connection and forwards nothing is
  reconnected. A probe that loses the connection does not double its
  device's back-off, as the read that loses it counts toward no demotion:
  that device is probed again as soon as the new connection is up.
- **How long the run takes** (ruled by the product owner on 2026-12-14,
  #382; D-290). A retry waits its turn behind the other due polls (6.2,
  D-138), so when every unit falls silent at once the attempts go round
  the line (1 + `retries`) times before a request of each unit has timed
  out after its retries. With `E` eligible units the connection is lost
  about (1 + `retries`) x `E` x (`timeout` + `q`) after they fall silent,
  and up to (1 + 1/`R`) times that while failing requests take their
  share of the line (6.2 step 3b). With the defaults: about 150 s for 50
  units and 300 s for 100 (162 s and 324 s measured; 301 s for 100 of
  which 20 were failing already). The points go COMM_FAIL long before the
  close, in the first round: each unit's at the latest one period of its
  poll group, or `retries` x `timeout` if longer, after its own first
  time-out (D-140, J2), so the last unit's about `E` x (`timeout` + `q`)
  after the silence (measured with the defaults: the first after 3 s, the
  median after 28 s and 53 s, the last after 52 s and 102 s for 50 and
  100 units). Until then a point keeps its last value, STALE by
  `max_age`. A path that is really dead ends sooner by `TCP_USER_TIMEOUT`.
- **`rtu_over_tcp`:** a read timeout closes nothing, except on a
  `side_effect` range (above; 0.33); the worker applies the quiet-time rule
  of 7.2 before the next request. A write timeout closes, as above. An answer with another unit id than the request
  is dropped and counted, as a late answer of an earlier request; it is not
  a broken answer and counts against no unit.
- **A broken frame on `tcp`** (`FrameState::BROKEN`) closes the connection:
  a stream has no frame boundary to return to, and the rest of a frame with
  a bad length would be read as the next answer. It is a close the driver
  makes itself (below).
- **A lost connection by the run of consecutive timeouts** applies the
  rules of a lost connection at once (ruled by the product owner on
  2026-12-14, #382; D-139, D-290): every device of the channel becomes
  `CONNECTING`, its points BAD with COMM_FAIL; the timeout that lost the
  connection is not counted toward its device's demotion (7.4); then the
  reconnect follows, at once, or with the `reconnect` back-off after a
  second close before any valid answer (above).
- **A close the driver makes itself** (a write timeout, a side-effect read
  timeout, a partial send, a broken frame) is followed by an immediate
  reconnect. If the
  reconnect succeeds within `connect_timeout` (CS) of the close, no device of the channel is marked COMM_FAIL: their tags keep
  their values and go STALE only by `max_age` (7.5); demotion counts and
  device states are kept; no identity check runs unless a device restarted
  (7.6). Orders queued for the other devices wait for the reconnect, within
  their deadlines. If the reconnect does not succeed within
  `connect_timeout` (a gateway that frees its session slowly, a device with
  one or two sessions that refuses the reconnect while its half-open
  session lasts), the rules of a lost connection apply: every device of the
  channel becomes `CONNECTING` with COMM_FAIL, and its alarms follow
  (R-17).
- The socket's user timeout (`TCP_USER_TIMEOUT`) is set from the
  connection-loss rule, not from one request: `lost_after_timeouts` times
  the largest `timeout` or `write_timeout` of the channel's devices, at
  least 10 s, so that a short loss burst is not a lost connection for every
  unit. On `rtu_over_tcp`, where read timeouts never close, it is what
  detects a dead gateway. It bounds how long sent data stays
  unacknowledged, and the peer's TCP stack acknowledges a request before
  the device answers, so the time a device takes to answer is not part of
  it: `write_timeout_per_value` is not counted, and a long list's write does
  not trip it (#136 c17.3; D-141).
- **What remains.** A serial server or gateway behind `rtu_over_tcp`, a
  radio modem or a media converter on a serial line buffers on its own and
  may deliver a write after our timeout: "never executed late" holds up to
  our last byte. During an outage the reset of an abortive close does not
  reach the device, which keeps its half-open session until its own idle
  timeout; a device that allows one or two sessions and has none may refuse
  the reconnect until it is restarted. The template records `idle_timeout`
  (CS), and CW-607 warns.
- **Idle close.** While idle the worker waits on its socket too
  (`POLLRDHUP`) and reconnects when the peer has closed. Before a write it
  checks the socket once more. A write that cannot be sent because the
  connection is gone, before any byte left, is REJECTED with `COMM_FAIL`
  (nothing sent): the requester may repeat it.
- **Lost connection.** A connection the peer closed, or that failed, fails
  every device of the channel at once (`CONNECTING`, COMM_FAIL), without
  spending retries. The worker reconnects with the back-off of `reconnect`
  (CS), reset after the first valid answer other than a probe's, an
  identity read's or a `READ_NOW`'s, not after the connect: a device that
  accepts and closes at once must not be retried every second (#136 D-15;
  D-140, R10). A reconnect keeps failure counts and demotion: a demoted
  device stays demoted across a lost connection and is `DEMOTED` again once
  the connection is back, a refusing one `REFUSING`; a device that no
  request can probe is the exception (7.4) (#136 D-16; D-139).
- **Addresses.** Literal IPv4 and IPv6 addresses only (CS; ruling O-7):
  a host name would mean a resolver call on the worker, with no deadline
  the driver can enforce. Connect has its own deadline, `connect_timeout`.

### 7.4 Demotion and recovery

- A device is demoted after `demote_after` consecutive failed requests
  (CS), counted across poll groups. A request is one failure after its
  retries, not one per attempt.
- What counts: a timeout, a broken answer, a gateway that cannot reach its
  device or whose device did not answer (annex A). What does not: busy, `NO_VALUE`, `ABSENT`, and any
  failure within `startup_grace` after connect or a detected restart.
  A request whose failure counts is failing (6.2 step 3b) until it
  answers.
- Devices that share a unit id (3.4) share one failure count: a dead unit
  costs `demote_after` requests once, not once per slice. One probe serves
  every demoted device of a unit, and its answer recovers them all.
- A demoted device: tags BAD with COMM_FAIL; no polls; one probe request
  every `backoff`, doubling to `backoff_max` (CS); a probe that succeeds recovers it to
  `INITIALISING`, then `RUNNING`.
- **The probe back-off** doubles at each failed probe. It starts from
  `backoff` again only after the first poll that answers, not after the
  probe (#136 D-15; D-140, Q3). A demotion that follows a probe's recovery
  with no answered poll in between doubles it again, up to `backoff_max`
  (#136 c12.5; D-147, G6): a unit that answers its probe and fails its
  polls backs off to `backoff_max`. Each demoted unit of a channel has its
  own back-off, and a probe that recovers one unit brings no other unit's
  probe forward: a unit that answers again is found within its back-off,
  at most `backoff_max` (300 s by default), plus the floor and the spacing
  of floor probes below (#136 c8.5; D-138).
- **What a probe reads** (#136 c8.1; D-366). A probe never reads a
  `side_effect` or `exclusive` range (6.6). It is the device's probe request
  (a planned request outside every `side_effect`, `exclusive` and `no_read`
  range and outside every chain, as 6.5's keep-alive, else the shortest part
  of a chain that reads no side effect); else its identity cycle (3.6),
  which reads no such range; else one whole poll cycle, if no request of it
  reads such a range. A device with none of these is never probed, and
  configuration schemas CW-609 names it at stage 7. Once `DEMOTED` or
  `REFUSING` it is polled again only after a reconnect (a connection made
  after the old one was lost; a close the driver made itself and resumed
  within `connect_timeout`, 7.3, is not one) or a restart (a reload that
  changes the device, or of the process). On a serial line, or on a
  connection that other devices keep alive, only a restart polls it again.
  A `READ_NOW` cannot end it (8.14): such a device has no point a
  `READ_NOW` may read.
- **A dead block of a live device** (#136 c8.6; D-140, G8, K1, K5). A
  planned request that fails after its retries `demote_after` times in a
  row while its device answers others rests for its own back-off,
  `backoff` doubling to `backoff_max`, and is polled once at the end of
  each rest; its points stay BAD with COMM_FAIL, and an answer or a
  reconnect ends the rest. No request of a chain of companions rests, and a
  resting request is never the keep-alive.
- **Probe budget.** Probes are sent only in time no due request needs, at
  most one probe in flight per channel, with the device's timeout but at
  most 1 s, so that 200 dead devices behind one gateway at night do not
  starve the live ones (CS may lower the bound). In detail (#136 D-14, D-9,
  c12.6; D-138, G7, J1, N1):
  - A probe goes only when no order and no request of a started cycle, a
    retry or a chain waits, pacing included, and no poll falls due within
    its time-out, unless the window before that poll, less the quiet time
    of a serial line (7.2), is at least 100 ms (or the time-out, if
    shorter); the window then caps the probe's time-out.
  - Only a probe request is sent in a window, once per due time; a probe by
    a poll cycle or an identity cycle (above) waits its whole time-out. A
    windowed probe that times out is no failed probe: the back-off does not
    double and the due time stands.
  - A probe 10 probe time-outs past its due time (its floor) goes with its
    whole time-out ahead of due polls, the oldest first, at most one such
    probe per channel in any 11 probe time-outs, and never while a chain of
    companions is in progress on the channel. Floor probes cost the live
    devices at most one probe time-out in every 11, and each dead device is
    probed at the latest (overdue devices + 1) x 11 probe time-outs after
    its floor.
- **Refusal of service.** An answer that refuses service (2.2) is no
  failure and empties the unit's count, but it makes no device `RUNNING`.
  When every request of a device that ends in a full poll period (the
  longest period of its channel's poll groups), after `startup_grace`,
  ends in such an answer, the device is `REFUSING`: tags BAD without
  COMM_FAIL; no polls; one probe every `backoff`, doubling to
  `backoff_max`, within the probe budget, as a demoted device. Any other
  answer (`ABSENT` and an unmarked `DEVICE_INVALID` included), or a
  failure, starts the period again; busy leaves it. Only marked answers
  count: an unmarked `DEVICE_INVALID` never makes a device `REFUSING`.
- A probe of a refusing device answered by anything but a refusal recovers
  it to `INITIALISING` (identity check, `startup_grace`), then `RUNNING`;
  never straight to `RUNNING`. A full poll period of refusals after that
  makes it `REFUSING` again. A probe of a demoted device answered with a
  refusal recovers it to `INITIALISING` too: the device is alive. A lost
  connection keeps a device `REFUSING`.

Phase 2.

### 7.5 Staleness

**Ruled by the product owner on 2026-11-23 (X-11).** Reference 6.2: "If a
point is not refreshed within its `max_age`, its tag gets the `STALE`
flag." This contract reads "refreshed" as "confirmed".

- A polled point is STALE when no read of it has succeeded within its
  `max_age` (CS). STALE is added to its last value and quality, once, and
  cleared by the next good read. It is checked at every transaction
  boundary, so a healthy device's points are not marked late by their
  neighbours' timeouts.
- Room: a reported point is STALE when, within `max_age`, there was no
  report of it, no integrity answer that includes it, and no link
  supervision that proves the session alive.

### 7.6 Device restart

A device's restart is detected from a configured indication (CS
`restart_indication`: a run-time counter going backwards, a power-up flag, an
identity change). The device goes back to `INITIALISING`: identity check,
points NOT_INIT until read, selections end, refreshes stop. Re-sending
device-side settings is room. `decreases` fires on every decrease, a
counter's wrap included: one false restart per wrap period (every 18.2 h
for a 16-bit counter of one count per second), with the effects above:
one more identity check, and `startup_grace` re-armed at most once per full
poll period; a missed restart would leave a swapped device unchecked (#136 c36.1;
D-147, M6). Phase 2.

## 8. Write requests

**Review by a person:** this whole section is command handling, select
before operate and fail-safe behaviour.

Nothing here relaxes TD: requests are delivered at most once; requests still
queued at attach are answered ABORTED by the library; expired and
over-long requests are answered EXPIRED by the library and never reach the
driver; every request needs its event record accepted before it is posted
(TD 9.2, 9.3). The requester posts that record; neither the library nor
the driver can check the pairing. The one place where this contract
qualifies "no audit, no action" is a fail-safe action (8.13), and it is an
open ruling.

### 8.1 Requests and orders

The command thread takes a `WriteRequest` (TD 9.4) and, once the checks of
8.2 that need no device pass, hands the worker an order: the request, the
generation it was taken in, the output's compiled configuration, and the
action. Operations: `DIRECT` writes; `SELECT`, `OPERATE` and `CANCEL` as in
8.6; `READ_NOW` as in 8.14.

### 8.2 Checks, in order

The first check that fails answers the request and stops it; nothing is
sent to the device. Every check runs for every source.

| # | Check | Thread | Fails with |
| --- | --- | --- | --- |
| 1 | The library's: not expired, lifetime within 60 s, the record valid (TD 9.2, 9.4) | Library | EXPIRED, or passed over |
| 2 | The target is a point of this driver with an output, or a readable point for `READ_NOW` | Command | REJECTED, `UNKNOWN_TARGET` |
| 3 | The operation is allowed for the output's kind (8.3) and control model: `SELECT`, `OPERATE`, `CANCEL` only on an `sbo` output; `DIRECT` from OPERATOR only on a direct output; `DIRECT` from AUTO or REMOTE on either. On an output of R-22 (8.13, "Interim"), or an output its protocol cannot write yet (`held`, with its reason: `CompiledOutput::held`, set by the protocol's `configure` from the output's digested keys alone; check 3 tests only whether the reason is empty), `DIRECT`, `SELECT` and `OPERATE` are refused, so no selection is made that no `OPERATE` could use; `CANCEL` follows its own rules (with no selection possible, OK `NOTHING_TO_CANCEL`); `READ_NOW` is allowed. A `held` output is never written: no fail-safe write of it is attempted, nor any `at_start` write, and each is logged as one that cannot be carried out (11.3) | Command | REJECTED, `WRONG_CONTROL_MODEL`; REJECTED, `NOT_SUPPORTED` (R-22 or `held`, nothing sent) |
| 4 | The value: of the tag's type; finite (NaN and infinity are refused before any limit is compared); one of the kind's values (8.3); within the output's limits (CS 7.2); convertible to the raw type (8.4) | Command | REJECTED, `INVALID_VALUE` |
| 5 | Source against mode (reference 8.1, below) | Command | NOT_AUTHORISED |
| 6 | For AUTO, on an output whose area is `local_blocks_auto` (CS 7.1): the area's local-panel input (`authority.local_panel.input`, CS 7.1: the digital input of the physical local/remote switch, reference 8.3) reads GOOD and not active. While it is active, and while it is not GOOD (fail closed, ruling R-16), AUTO is refused. LOCAL_TIME and TIME_UNCERTAIN are not counted as flags of the input (ruling c59, D-362) | Command | NOT_AUTHORISED, `LOCAL_AUTHORITY` |
| 7 | Selection rules (8.6) | Command | REJECTED, `NOT_SELECTED`, `ALREADY_SELECTED`, `SELECTION_MISMATCH`, `SELECTED` |
| 8 | Device state (3.5): `DISABLED`, `MISMATCH`, `DEMOTED`, `REFUSING`, and `INITIALISING` before its identity check has passed (R-12; a `READ_NOW` on a demoted or refusing device is a probe instead, 8.14) | Command | REJECTED, `CONFIG_MISMATCH` (disabled, mismatch) or `DEVICE_UNAVAILABLE` (demoted, refusing, initialising) |
| 9 | Write rate limits (8.9) | Command | REJECTED, `RATE_LIMITED` |
| 10 | The order queue to the worker has room | Command | REJECTED, `BUSY` |
| 11 | When the worker starts the order: the connection is up; `expiry_mono_ns` checked on the worker's clock right before the first byte (TD 9.2); for AUTO, check 6 again right before the first byte, never between the steps of a list (R-21) | Worker | REJECTED, `COMM_FAIL` (nothing sent); EXPIRED; NOT_AUTHORISED, `LOCAL_AUTHORITY` (nothing sent) |

**Check 5, source against mode** (decision D-92). The mode tag of the
output (owned by `scada-cmd`; coding 1 AUTO, 2 MANUAL, 3 REMOTE, agreed with
CS) is read at the check.

- OPERATOR: only while the mode reads MANUAL with GOOD quality.
- REMOTE: only while it reads REMOTE with GOOD quality.
- AUTO: while it reads AUTO with GOOD quality; and, as the product owner ruled on 2026-11-23 (O-2), while it reads BAD with OWNER_DOWN as its
  only flag besides LOCAL_TIME and TIME_UNCERTAIN (c59, D-362) and a stored
  value of AUTO. Only `scada-cmd` changes the mode,
  so while it is down the stored mode cannot change, and automatic control
  continues. Reference 14.4 keeps `scada-cmd` out of the watchdog chain, so
  the reference does not make control depend on it. This uses the stored
  value of a tag that reads BAD, an exception to the rule of 5.2, for this
  check only. TD 6.2 allows it: a read with the OWNER_DOWN overlay returns
  the stored record unchanged, and when the owner's region is missing the
  value is 0, which fails the check. NOT_INIT, any other flag (RESTORED
  included), a value that is not 1, 2 or 3, and a read that is not
  `SCADA_OK` fail the check for every source (fail closed). LOCAL_TIME and
  TIME_UNCERTAIN are not counted as flags here: they describe the
  timestamp, not the value (the committee's ruling c59 on #136, D-362). So AUTO writes
  are refused in the moment after a restart of `scada-cmd` until it has
  written its mode tags; `scada-cmd` writes them before anything else
  (phase 5).
- In phase 2, before `scada-cmd` exists, tests own the mode tag.

`scada-cmd` checks value limits, interlocks, authority and mode itself
(reference 8.2). The driver checks again because AUTO and REMOTE requests do
not pass through `scada-cmd` (reference 8.4), and because the driver is the
last place before the device. The driver does not evaluate interlocks: they
are in the logic for AUTO (reference 8.4) and in `scada-cmd` for OPERATOR.

### 8.3 Command kinds

The output's `kind` (CS 7.2) decides what a request may carry and what is
sent. Decision D-99. CS cites this table.

| Kind | Target and request type | Request values | What is sent | Safe action (8.13) | Phase 2 |
| --- | --- | --- | --- | --- | --- |
| `single` | BOOL | 0 or 1 | The address's `off` or `on` encoding, or the value converted (8.4) | `safe_state: on \| off` | Yes |
| `double` | INT64, the double-point coding (5.4), also on two coils | 1 (open, off) or 2 (closed, on); 0 and 3 refused | The `off` or `on` encoding | `safe_state: off \| on` (off is 1 open, on is 2 closed) | Yes |
| `setpoint` | The target's type | Any finite value within the limits | The value converted to raw (8.4), with the address's write encoding | `safe_state: { value } \| { raw }`, `release` | Yes |
| `step` | INT64 | +1 or -1 | The `on` (raise) or `off` (lower) encoding, once | None | Yes |
| `pulse` | BOOL | 1 only | The `on` encoding, once; the device makes the pulse | None | Device-timed only |
| `trigger` | BOOL | 1 only | The configured value, once (a reset, a group switch, an acknowledge); `on_only` | None | Yes |
| `latch` | | | Behaves exactly as `single` in the driver; reserved by CS (CF-210) | | No |

- A kind or encoding with no `off` value (`on_only`, a `mask` point with no
  off value) refuses 0 at check 4 (`INVALID_VALUE`). Nothing is ever "sent
  as nothing".
- For `step`, `pulse` and `trigger` the fail-safe keys must be `hold`
  (CF-719): there is no state to return to.
- **A master-timed pulse** (write on, wait, write off; a `duration` on a
  pulse) is refused by CS in phase 2 (CF-720): an off write that times out would leave the output energised,
  and no write is retried (8.9). Such a pulse belongs in the device, or in a
  control program with a timer block that posts the off request again each
  cycle until it succeeds (O-16, ruled 2026-11-23, recorded in CS). Room for a later minor version: the trailing edge as the one
  write repeated until it succeeds or is reported failed with an alarm, run
  as an exclusive sequence timed at transaction boundaries.
- `pulse` and `trigger` are never refreshed (8.12).
- X-16: a setting-group switch is a `trigger`; settings edits are out of
  scope (X-16, ruled 2026-11-23).

### 8.4 Engineering value to raw value

Decision D-94. **Review by a person.**

- A request carries the engineering value in the tag's type (TD 9.4). The
  raw value is the inverse of the point's scaling (5.1, step 4).
- **Which path** is CS 7.2's rule, cited here: the integer path when the
  target is INT64 or UINT64 and `scale` is absent or has an integer `gain`
  and an integer `offset` (an absent gain and `divide_by: 1` count as a
  gain of 1, an absent offset as 0); an integer target takes no other scaling (CS 4.7, CF-517); binary64
  otherwise.
- **Integer path:** the result is the exact integer and must fit the raw
  type; (value − offset) must divide by the gain exactly; otherwise
  `INVALID_VALUE`. No value goes through binary64, which would lose values
  above 2^53.
- **Binary64 path**, with contraction off:
  - `scale: { gain, offset }`: raw = (value − offset) / gain;
  - `scale: { divide_by, offset }`: raw = (value − offset) × divide_by;
  - then, for an integer raw type, rounded half away from zero; for
    `float32`, rounded to nearest, ties to even.
- The result is refused with `INVALID_VALUE` when it is not finite, or
  outside the raw type's range (for `float32`, when it overflows to
  infinity).
- A point with `enum`: the value must be a defined code, written as the
  code. A double point: by its `on` and `off` encodings.
- Not writable (refused at configure, CS code): a point with
  `exponent_from` (the exponent is the device's), `mod10k`, `datetime`,
  `epoch`, `string`, and a `bit` or `field` without a `write.mask` (the
  framework never reads, changes and writes back a word).
- `safe_state` and `limits.release` state their domain (CS 7.2): `{ raw:
  <pattern> }` is written as the pattern, without conversion; `{ value:
  <engineering> }` is converted like a request.
- `divide_by` is the exact form: (value − offset) × divide_by has no
  rounding of the gain. A half-way case under `gain` depends on the binary
  form of the gain (12.45 on a gain of 0.1 need not give 125); templates
  that need exact decimal steps use `divide_by`.
- Golden vectors (conformance test 5) cover the conversion: 12.5 kW with
  `gain: 0.1` on `int16` is raw 125; 75.0 % with `divide_by: 10` is raw
  750; a value that rounds outside `int16` is refused; 2^53 + 1 on a UINT64
  tag with gain 1 is written exactly.

### 8.5 Write encodings

An output's encoding is an ordered list of protocol writes per value, from
the point's `address` (CS annex A.5): fixed values, separate addresses for
on and off, inverted polarity, a whole word with a mask, exactly the
quantity a device demands, a write type other than the read type. The
protocol compiles it at `configure` and refuses what it cannot send.

- A list is sent in order as an exclusive sequence (6.6). If a write of the
  list fails after an earlier one succeeded, the result is DEVICE_ERROR
  with reason `PARTIAL`, the rest is not sent, and the framework reads back
  every member that has a read-back point (8.10).
- A frame protocol fills an output's `on` and `off` lists only from an
  explicit encoding of its target (CS A.5: `value`, `values`, `on` and
  `off`, `mask`); a target written as its converted value carries the value
  list alone. The framework relies on it: an output whose target has
  `invert: true` and an `on` or `off` list is refused, CF-646 (17.1; 0.41,
  D-363). A HAL's lists are its own (one write of the line, 13.5), never
  an encoding.
- The framework never reads a word, changes bits and writes it back, and
  never resends a stored image of a word.
- Writes of several tags in one request (a curve, a table) are not in
  phase 2: a request has one target (TD 9.4). Room: a write group as one
  output.

### 8.6 Select before operate

**Ruled by the product owner on 2026-11-23 (X-1 and X-7), as drafted.**
**Review by a person.**

Reference 6.4: "Where a protocol has a native select-before-operate
procedure, the driver must use it for `SELECT` and `OPERATE` requests.
Where it does not (Modbus), the driver accepts `OPERATE` after a `SELECT`
held by the command gateway (section 8.2)." Native select is a property of
the device and point, declared by the protocol (X-1, option (b)). Phase 2
implements the gateway select; a native select over Modbus, where a device
has one, is room until its procedure is documented (annex A).

**Selections.** The command thread keeps one selection per output. It holds
the SELECT's request id, source, `user_id`, value, time, the mode it was
made in, and, for a native one, the channel's connection epoch (2.4).

**Rules:**

1. A SELECT on an output with a live selection is refused
   (`ALREADY_SELECTED`), whoever sends it.
2. An OPERATE or CANCEL must name, in `select_request_id`, the request id
   of the live selection of its target, with the same source and
   `user_id`; an OPERATE also the same value. Otherwise `NOT_SELECTED` (no
   live selection with that id) or `SELECTION_MISMATCH`.
3. A selection ends at the first of: its OPERATE (whatever the result); its
   CANCEL; its timeout; a change of the output's mode tag; a change of the
   channel's connection epoch while a native selection is outstanding
   (counted in `sys.dev.<device>.selections_lost`); a reload of the output;
   a generation change; a driver restart (TD 9.2).
4. A DIRECT on an output with a live selection is refused (`SELECTED`): an
   AUTO write must not act on an output an operator holds.
5. The driver times its selections itself (TD 17, item 19). The timeout is
   the output's `select_timeout` (CS, at most 60 s).
6. A CANCEL with no live selection is answered OK with `NOTHING_TO_CANCEL`;
   nothing is sent. A CANCEL of a live native selection, and its timeout,
   send the device's cancel when the protocol has one.
7. A native selection is shown in `<output>.device_selected` (BOOL, owned
   by the target's channel worker, generated by CS only where the protocol
   declares a native select; never in phase 2), so that `scada-cmd` sees a
   selection the device lost.

**Gateway select** (every point in phase 2): a SELECT that passes the
checks makes the selection and is answered OK, with no device I/O. Its
OPERATE writes the value as a DIRECT would.

**Native select** (room), per output `native_select` (CS 7.2), decision
D-89 (X-7):

- `at_select` (the default): SELECT makes the device's select at once; the
  device's checks answer at select time; OPERATE makes the device's
  operate; CANCEL and the timeout make the device's cancel. CS refuses a
  `select_timeout` above the device window.
- `at_operate`: the gateway holds the operator's selection, and the driver
  runs the device's select and operate back to back at OPERATE:
  1. SELECT: checks 2 to 10 run, the driver makes a gateway selection and
     answers OK. **Nothing on the device is verified** (not that it is
     reachable, not its local state, not its interlocks).
  2. OPERATE within `select_timeout`: checks 2 to 10, with rule 2.
  3. The worker starts it at the next boundary, before any due poll (6.2),
     with check 11.
  4. It sends the device's select; deadline the earlier of the expiry and
     the device's request deadline (7.1).
  5. On a positive answer at `t_sel` it checks the expiry and sends the
     operate at once, with no other request to that device between (6.6).
     If `t_sel` plus the device window would pass first, it sends the
     device's cancel and answers REJECTED with `SELECT_EXPIRED`.
  6. It waits for the operate's answer, to the earlier of the expiry and
     its deadline.
  7. Results: select refused, REJECTED `SELECT_FAILED` with the device's
     cause; select unanswered, the device's cancel and REJECTED
     `SELECT_FAILED` (no operate was sent); operate refused, REJECTED with
     the mapped reason; operate unanswered, TIMEOUT `NO_RESPONSE` (and 7.3);
     operate accepted, OK. The selection ends in every case.

  Steps 3 to 7 take at most one boundary wait, two requests and one step
  between them: about 2 s at a device timeout of 1 s, within the expiry
  `scada-cmd` sets. CS refuses an `at_operate` output whose device window
  is below twice the device's request deadline.
- A `DIRECT` from AUTO or REMOTE on a point whose device requires a select
  runs steps 3 to 7.

### 8.7 Expiry

- The library answers EXPIRED what expired before the driver takes it (TD
  9.2). The worker checks the expiry again right before the first byte
  (check 11) and before each write of a list. A list interrupted by expiry
  is DEVICE_ERROR `PARTIAL` when something was sent, EXPIRED when nothing
  was.
- A request deadline is never later than the request's expiry. A write
  whose answer has not arrived by its deadline is TIMEOUT `NO_RESPONSE`,
  and on TCP its connection is closed abortively first (7.3).
- A request is never executed after its expiry (up to our last byte, 7.3),
  never twice, and never after the driver detached from the generation it
  was taken in (9).

### 8.8 Results

One result per request taken, posted by the command thread (TD 9.2) at the
request's final outcome. A result the queue refuses (`SCADA_E_FULL`) is
posted again at each wake of the command thread until the request's expiry,
then counted in `sys.proc.<process>.answers_dropped`. Status values are the
seven of TD (frozen); the driver adds a reason and the raw protocol code
in `WriteResult.protocol_error` (decision D-85):

```
protocol_error = (reason << 16) | raw        // reason 0 .. 32767, raw 0 .. 65535
```

- `raw` is the protocol's own code (a Modbus exception code), or 0. A raw
  code wider than 16 bits is given as 0xFFFF here and in full in
  `sys.dev.<device>.last_status`.
- What the field means today: TD 9.4, `int32_t protocol_error; //
  driver-specific, 0 if none`; reference 5.3 lists "protocol error code".
  The library checks only `status` and the reserved fields (TD 14.1), and
  no consumer reads `protocol_error` before phase 5. The packing keeps the
  field driver-specific for the library and 0 when there is nothing to
  say. **Ruled by the product owner on 2026-11-23 (R-4)**, as drafted; the
  raw code alone here, with the reason in a diagnostic tag, was not taken.

| Reason | Value | Status | Meaning | Requester may retry |
| --- | --- | --- | --- | --- |
| (none) | 0 | OK | Accepted by the device | |
| `ALREADY_IN_POSITION` | 1 | OK | The device reports nothing to do | |
| `NOTHING_TO_CANCEL` | 2 | OK | CANCEL with no live selection | |
| `UNKNOWN_TARGET` | 10 | REJECTED | Not an output of this driver | No |
| `WRONG_CONTROL_MODEL` | 11 | REJECTED | Operation not allowed for the output, or refused by the device for its control model | No |
| `INVALID_VALUE` | 12 | REJECTED | Type, finiteness, kind, limits, raw range, or refused by the device | No |
| `NOT_SELECTED` | 13 | REJECTED | No live selection with that id | Select again |
| `ALREADY_SELECTED` | 14 | REJECTED | A live selection exists | No |
| `SELECTION_MISMATCH` | 15 | REJECTED | Source, user or value differ from the SELECT | No |
| `SELECT_FAILED` | 16 | REJECTED | The device refused or did not answer its select; no operate sent | No |
| `CONFIG_MISMATCH` | 17 | REJECTED | Device disabled or in `MISMATCH` | No |
| `RATE_LIMITED` | 18 | REJECTED | A write rate limit (8.9) | Later |
| `BUSY` | 19 | REJECTED | The order queue was full, or the device answered busy and did not execute | Yes |
| `REJECTED_INTERLOCK` | 20 | REJECTED | The device's interlock refused | No |
| `REJECTED_SYNCHROCHECK` | 21 | REJECTED | The device's synchrocheck refused | No |
| `REJECTED_LOCAL` | 22 | REJECTED | The device is in local control | No |
| `REJECTED_MODE` | 23 | REJECTED | A permanent state refusal of the device | No |
| `NOT_SUPPORTED` | 24 | REJECTED | The device does not have the function | No |
| `COMM_FAIL` | 25 | REJECTED | Not connected, or a gateway did not forward it; nothing reached the device | Yes |
| `SELECT_EXPIRED` | 26 | REJECTED | The device window passed before the operate (8.6); cancel sent | Give it again |
| `DEVICE_UNAVAILABLE` | 27 | REJECTED | Device demoted or refusing (check 8) | Later |
| `SELECTED` | 28 | REJECTED | DIRECT on an output with a live selection | No |
| `PARTIAL` | 30 | DEVICE_ERROR | Part of a list of writes was applied | Read the feedback first |
| `DEVICE_FAULT` | 31 | DEVICE_ERROR | Any other error answer | No |
| `NO_RESPONSE` | 40 | TIMEOUT | Sent, no answer: executed or not is unknown | Read the feedback first |
| `TIMEOUT_CONFIRM` | 41 | TIMEOUT | No confirmation of a two-phase write (room) | Read the feedback first |
| `TIMEOUT_TERMINATION` | 42 | TIMEOUT | Confirmed, no termination in time (room) | Read the feedback first |
| `EXPIRED_BEFORE_SEND` | 50 | EXPIRED | Check 11 | No |
| `NOT_STARTED` | 60 | ABORTED | Taken, not started, and the generation retired or the driver stopped (9) | No |
| `LOCAL_AUTHORITY` | 70 | NOT_AUTHORISED | Check 6 | No |
| (none) | 0 | NOT_AUTHORISED | Check 5 | No |

- "Requester may retry" is guidance for `scada-cmd` and `scada-control`;
  the driver never retries a write (8.9).
- **A gateway's answer to a write** (ruling R-19). `UNREACHABLE`: the
  gateway did not forward the request; REJECTED `COMM_FAIL`, which may be
  retried. `TARGET_SILENT`: the gateway forwarded the request and its
  device did not answer, so the write may have been carried out; TIMEOUT
  `NO_RESPONSE`, as a write sent and not answered. It is not retried,
  awaits its readback as any outcome of which something was sent (8.9),
  and counts toward demotion (7.4). The connection is not closed for it:
  the stream is intact, and the abortive close of 7.3 is for a frame the
  kernel may still deliver. On a later step of a list it is DEVICE_ERROR
  `PARTIAL` (8.5), as any failure of a later step.
- The mapping from protocol codes to reasons is the protocol's, overridable
  per device type in configuration (CS).
- **Two-phase writes** (room). A protocol whose write is confirmed and
  later terminated completes once, at termination, within the output's
  `termination_timeout` (CS; default the request's expiry), so a two-phase
  command is bounded by the 60 s request lifetime (TD 14): a drive that
  travels longer ends as `TIMEOUT_TERMINATION` although it works. Checked
  against reference 8.2: `scada-cmd` shows EXECUTING from its post to the
  result; a refusal at confirmation arrives as fast as a one-phase one; its
  `feedback_timeout` starts at the result. A second result per request
  would be dropped by the requester as a duplicate id (TD 9.2), so it would
  be a change to TD. The stage is published for people in
  `sys.dev.<device>.last_command_stage`; a per-output stage tag is room.
- Static protocol options of a command (a qualifier, check bits, an
  originator) come from the target point's `address` (CS annex A.5). The
  frozen `WriteRequest` needs no room for them.

### 8.9 No retry, rate limits, storage

**Review by a person.**

- The framework never resends a write once any byte of it was sent, for any
  source (reference 14.4: "no automatic retry of operator commands"; for AUTO
  the next cycle of `scada-control` decides). A write that timed out is
  TIMEOUT `NO_RESPONSE`. A trigger and a pulse are sent once.
- A device's "busy, not executed" answer to a write is REJECTED `BUSY`; the
  requester decides. `busy_retries` (CS) applies to reads only.
- Rate limits (CS `write_limits`: `min_interval`, `max_per_day`, on any writable point, required with `storage: nvm`) are checked
  at check 9 and counted when the first byte of the write is sent, so a
  request refused later uses nothing. Nothing bypasses them but a reload
  with a new limit. Phase 2 keeps the counts in memory: a driver restart
  starts a new day count, so n restarts allow n times the daily writes.
  Durable counts are room.
- `storage` is required on every writable point (CS); `nvm` points have no
  cyclic source (no `refresh`, no control block, CS).

### 8.10 Accepted is not done

- OK means the device accepted the write by its protocol, nothing more.
  Devices accept writes they ignore (a command bit that acts only through
  site logic, a value outside a range the device discards, a reset ignored
  in a locked mode). Whether the plant followed is decided by `scada-cmd`
  from the feedback within `feedback_timeout` (reference 8.2, step 10). The
  driver never reports a command as having reached its feedback.
- Read-back: after an OK, PARTIAL or TIMEOUT write, when the output's
  feedback point is on the same channel, the framework schedules a
  `READ_NOW` of it after its `settle` time (CS), and after an edge command,
  so that the feedback is fresh when `scada-cmd` compares it. A feedback on
  another channel or driver is read by its own poll. The read-back is not
  part of the result.
- A write-only point with a tag and no read-back: the framework writes the
  value last written with UNCERTAIN and LOCAL_TIME, the source time the time
  of the OK. UNCERTAIN marks "written, not confirmed". A `wo` point is never
  polled.

### 8.11 Other masters

Another master's commands show only as changes of the feedback, which the
driver reports like any change. A refreshed setpoint (8.12) overwrites
another master's value at every period: the template says so where a
device has a second setpoint source.

### 8.12 Refresh of setpoints

**Review by a person.** Phase 5; room in phase 2. Decision D-90; ruled by
the product owner on 2026-11-23 (X-5, section 18).

Some devices drop a setpoint after a validity time, or fall back when
setpoints stop. The framework refreshes them:

- Only a `setpoint` output may have `refresh` (CS); never one that is
  `dangerous`, `sbo` or `nvm` (CS refuses them).
- **The refreshed value** is the value of the last request for the output
  that this driver executed with result OK in this generation (the
  **refreshed request**). The framework writes it again every period, as
  part of that request: its event record covers the refreshes, and says
  that the output refreshes (the journal schema of phase 5). No new record
  is posted per refresh.
- A refresh is made only while all hold, checked before each: the mode tag
  reads the mode of the refreshed request's source, GOOD (as check 5); the
  request tag of that mode (reference 8.1) reads GOOD, not STALE, not
  OWNER_DOWN; the generation is the refreshed request's; the driver has not
  restarted; the device is usable. The request tag need not hold the
  refreshed value: after a refused request it holds the refused value.
- **Check 6 before each AUTO refresh** (R-20, an erratum to match R-16):
  before the first write of each refresh of an AUTO request, the area's
  local-panel input is checked as check 6 checks it (the same predicate),
  never between the steps of a list. When it fails, the refresh ends:
  `<output>.refresh` reads 2 and the end's record is posted. It does not
  resume by itself.
- **A new request for the output, and the refresh:**

| The new request | The refresh afterwards | `<output>.refresh` |
| --- | --- | --- |
| Executed with result OK | The new request becomes the refreshed request | 1 |
| Refused before anything is sent: a check of 8.2 or the library (status `REJECTED` with a reason of the driver, such as `INVALID_VALUE`, `RATE_LIMITED`, `BUSY` for a full queue, `COMM_FAIL`, `DEVICE_UNAVAILABLE`; `NOT_AUTHORISED`; `EXPIRED`; `ABORTED`) | The old refreshed request goes on, unchanged, while the conditions above hold | 3 |
| Sent and refused by the device: status `REJECTED` with a reason the device gave (`INVALID_VALUE`, `WRONG_CONTROL_MODEL`, `BUSY`, `REJECTED_INTERLOCK`, `REJECTED_LOCAL`, `REJECTED_MODE`, `NOT_SUPPORTED`), or `DEVICE_ERROR` `DEVICE_FAULT` | The old refreshed request goes on: the device answered that it did not take the new value | 3 |
| Sent and its outcome unknown: status `TIMEOUT` (`NO_RESPONSE` and the room reasons), or `DEVICE_ERROR` `PARTIAL` | Refreshing ends. The device may hold either value: writing the old one could undo a command the device took, and writing the new one would resend a write whose outcome is unknown (8.9; reference 14.4) | 2 |

- A refused request does not end the refresh, even when the operator meant
  to replace the value: the device keeps the last value it confirmed, and
  `<output>.refresh` 3 shows that the refreshed value is not the last one
  requested. The value 3 stays until a request is executed OK (1) or the
  refresh ends (2).
- **The refresh ends** when any condition above fails, or by the last row
  of the table. The end is visible: `<output>.refresh` (INT64, owned by the
  target's channel worker, CS 12.5: 0 none, 1 active, 2 ended other than by
  a new accepted request, 3 active on an older value after a refused
  request) is set to 2, and the main thread posts a best-effort event
  record of the end (8.13.5 rules). An alarm on 2 and 3 is phase 7's. The
  device's own fallback then acts (reference 14.4).
- What ends a refresh unplanned: a restart of `scada-cmd` (its request tags
  read OWNER_DOWN), any tag-set commit (a generation change), a new request
  sent but not answered. For a curtailment limit ordered by a grid
  operator, the device then falls back after its own time.
- Who re-establishes a standing MANUAL setpoint after such an end: nobody
  automatically; the operator gives it again, alerted by the tag.
  `scada-cmd` posting it again would need a journalled request with a
  system user id (TD 9.4 requires a non-zero `user_id` for OPERATOR); not
  in this contract.
- Refreshes obey rate limits and pacing, are never retried, and never
  select. A failed refresh is counted (`sys.dev.<device>.refresh_failures`)
  and the next period tries again; it does not change the refreshed
  request. A refresh that times out closes a TCP connection like any write
  (7.3) and is counted; it does not end the refresh, since its value is the
  one the device already confirmed.
- For AUTO, `scada-control` already posts again "whose refresh interval
  expired" (reference 7.2, step 3); an AUTO output uses one of the two (CS).

### 8.13 Fail-safe behaviour

**Review by a person.** Decision D-91. This section is the one definition
of fail-safe behaviour; CS 7.4 holds the keys and their defaults and cites
it. Keys: `on_shutdown: hold | safe | release`, `on_control_loss: {
action, after }`, `on_generation_change: hold | safe` (output keys),
`failsafe_retry` and `failsafe_max_refusals` (output keys),
`control_attach_grace` (per process, CS `data_plane.processes`).

**Interim, until the slices that carry out 8.13 and 8.12** (R-22, ruled by
the product owner on 2026-12-01). The driver loads every tree validation
accepts and reads every point. On an output whose `on_shutdown` or
`on_generation_change` is not `hold`, or that has a `refresh`, `DIRECT`,
`SELECT` and `OPERATE` are refused at check 3 with REJECTED `NOT_SUPPORTED`
and nothing sent, so no selection is made that no `OPERATE` could use;
`CANCEL` follows its own rules and, with no selection possible, answers OK
`NOTHING_TO_CANCEL`; `READ_NOW` and the read-back are unaffected. The
affected outputs are logged once at the start. `on_control_loss` is accepted and
logged at the start as "not acted on until phase 6" (control lost needs
`scada-control`). The compile and the check mode do not refuse these trees.
The rule ends output by output as the behaviour it guards is carried out.
From 0.15 check 3 refuses the same commands, the same way, on an output its
protocol cannot write yet (`held`, 8.2 check 3), whatever its fail-safe
keys; that refusal ends when the protocol writes the output.

#### 8.13.1 Cases and defaults

| Case | Key | Default, local output (`scada-io`) | Default, remote output (driver) |
| --- | --- | --- | --- |
| Orderly stop of the writer of the output | `on_shutdown` | `safe` (reference 6.5: "on shutdown") for a `single`, `double` or `setpoint`; `hold` for a `step`, `pulse` or `trigger` and a dangerous target (CS 7.2) | `hold` (O-12): a driver stop or update does not stop pumps |
| Control lost (8.13.2) | `on_control_loss` | `{ safe, after: 0s }` (reference 6.5: "when the control runtime's heartbeat stops") for a `single`, `double` or `setpoint`; `{ hold }` for a `step`, `pulse` or `trigger` and a dangerous target (CS 7.2) | `{ safe, after: 30s }` for a `single` or `double` output whose `safe_state` is `off` or `on`; `{ hold }` otherwise (O-12) |
| Generation change | `on_generation_change` | `hold`; `safe` when the limit is exceeded (CS 13.5, G6; O-18) | The same |
| `scada-cmd` down while the output is in MANUAL | None | `hold` | `hold`; a refreshed setpoint stops refreshing and the device falls back (8.12) |
| Connection to the device lost | None | n/a | An action in progress waits for the device (8.13.4); the device's own fallback acts meanwhile |
| `scada-io` crashes | `on_shutdown` | As the hardware leaves the line, then the stop step (13.4) | n/a |
| The whole system hangs | None | Hardware default (reference 14.4) | The device's fallback |

- `safe` writes the output's `safe_state`; `release` writes `limits.release`
  (raw or engineering as declared, 8.4; `setpoint` only, CF-723); `hold`
  writes nothing. Which kinds have a safe action is in 8.3; `safe` with
  `safe_state: hold` is refused (CF-722).
- **Remote switching outputs** (O-12, ruled 2026-11-23). A `single` or
  `double` output of a protocol driver whose `safe_state` is `off` or `on`
  goes safe on control loss, after 30 s: a pump run command on a remote I/O
  coil is the same function as one on a local line (reference 6.5). One
  whose `safe_state` is `hold` (a breaker that keeps its position) defaults
  to `hold`. A `dangerous` output is always `hold` (CS, CF-705). `setpoint`,
  `step`, `pulse` and `trigger` outputs keep the defaults of the table.
- **At an orderly stop** every remote output defaults to `hold`, so that a
  driver stop or update does not stop pumps. Consequence: a driver that is
  stopped and not started again leaves such outputs as they were; their
  devices' own communication-loss fallback, where configured, then acts.
  Local outputs keep `on_shutdown: safe` (reference 6.5).
- CS warns (CW-721) only where an output's explicit setting leaves a remote
  `single` or `double` output with a `safe_state` of `off` or `on` holding
  on control loss (`on_control_loss` with `hold`).
- **`after: 30s` for remote outputs.** Control lost already needs
  `scada-control`'s heartbeat timeout (TD 10.1; 500 ms by default for a
  real-time process, CS `heartbeat_timeout_ms`). The 30 s cover one
  restart of `scada-control` by its supervisor with back-off, its attach
  and its first full cycle with valid inputs (reference 14.4), so that a
  crash that recovers, or a stall of a few seconds, does not stop pumps and
  fans across the plant; a control process that is not back within about
  30 s counts as gone. Remote devices often have a communication-loss
  fallback of their own, which acts in any case if the unit dies. The local
  default stays 0 s (reference 6.5). CS allows
  0 s to 10 min per output.
- Outputs of a channel, device or output that a commit removes get their
  old `on_shutdown` at G3, like an orderly stop of their writer, and then
  nothing; G6 applies only to outputs present in both versions (CS 13.5;
  O-18). A writer slower into the new generation than the limit sends every
  `hold` output safe (O-18). If `scada-tagd` hangs, no RETIRING comes and
  nothing is made safe (O-19; 9.2).
- **A local output that the new configuration no longer serves** (removed,
  or disabled with its device or channel, by a reload or a generation
  change; the owner's ruling on #528; 0.44) writes its `on_shutdown` once,
  is journalled, and only then is its line released (13.5). With `hold`
  nothing is written, and nothing controls the line from there on: one
  journal record, "level no longer controlled", and a WARNING name the output
  and its level. That level is the value last written OK in this life of the
  process, never a measured one (13.2): `unknown` before any such write,
  after a write whose result is not known, and across a restart.
- After a restart `scada-io` compares the configuration recorded as last
  served (13.4) with the one it loads, and gives the same two records, level
  `unknown`, for each output of the recorded one with `on_shutdown: hold`
  that the loaded one no longer serves. `safe` and `release` need none: the
  stop step acted. Without a usable record it does nothing more; if the
  recorded configuration cannot be loaded it logs that at INFO.

#### 8.13.2 Control lost

**Ruled by the product owner on 2026-11-23 (R-18).** For one output,
**control is lost** when all of these hold:

1. **The output is in AUTO:** its mode tag reads AUTO with GOOD quality,
   or reads BAD with OWNER_DOWN as its only flag besides LOCAL_TIME and
   TIME_UNCERTAIN (c59, D-362) and a stored value of AUTO (`scada-cmd` down
   too; the exception of O-2, for this rule as for check
   5). Any other mode, and any other read of the mode tag, is not AUTO.
2. **`scada-control` is down:** the process that owns the output's auto
   request tag reads down by TD 10.1 (its heartbeat, its state, its
   region).
3. **The grace has passed.** In each generation, and after each attach of
   the writer, control is not lost before the first of these:
   - the writer has seen `scada-control` up once in this generation;
   - the writer has accepted an AUTO request for this output in this
     generation (it passed checks 2 to 10 of 8.2 and was taken to be
     written, whatever the write's result). Such a request proves that its
     controller was alive and acting, so no grace covers the level it may
     have set. A refused request, and one of an operator or a remote
     client, do not count (0.73, D-380);
   - `control_attach_grace` (CS, default 60 s) has passed since the
     writer's own attach.

   During the grace the output does what
   `at_start` (local, 13.4) or `on_generation_change` says. So a boot, a
   restart of the writer, or a new generation in which `scada-io` attaches
   before `scada-control`, does not send outputs safe; a `scada-control`
   that never comes up does, once the grace has passed. The grace is
   measured from the writer's attach, with the value of the configuration in
   force (0.72): a live reload neither starts it again nor ends it, but a new
   value shorter than the time since the attach ends it at once, and a grace
   that ended before the reload stays ended.
4. **`after` has passed** since 1 and 2 first held together after the
   grace (local default 0: at once, which is already the heartbeat timeout
   of TD 10.1 after `scada-control` stopped; remote default 30 s for a
   switching output, 8.13.1).

Control lost **ends** at the first of:

- `scada-control` reads up again;
- the mode tag no longer reads AUTO by rule 1 (an operator set MANUAL or
  REMOTE, or the mode tag reads anything else);
- a request for the output passes checks 2 to 10 of 8.2 (a newer accepted
  command supersedes the fail-safe action). The superseding lasts until
  rule 1 or 2 stops holding, or for the longer of `after` and the owner's
  `heartbeat_timeout_ms` (CS 12.2; TD 10.1) since the latest accepted
  request, whichever comes first; then control lost may start again with no
  newer accepted request. In AUTO the request comes from the controller
  judged down, so one stale request does not hold the fail-safe action off
  for as long as the controller stays dead (D-276);
- the writer stops or detaches (on stop, `on_shutdown` takes over).

The other two conditions:

- **Shutdown** (`on_shutdown`) holds from the writer's stop signal until it
  exits.
- **Generation change** (`on_generation_change`, and G6 for `hold`
  outputs) holds from the moment the writer's own measure of the limit
  passes after the RETIRING it saw (CS 13.5) until the writer has
  reattached; in the new generation the conditions are evaluated afresh,
  with the grace.

#### 8.13.3 The state of an output

Each output has one fail-safe state, per writer, shown in `<output>.failsafe`
(INT64, CS 12.5), owned by the thread that writes the target: `io.scan`
for a local output, the channel worker `drv-<protocol>.<C>` for a remote
one.

| State | `<output>.failsafe` | Meaning |
| --- | --- | --- |
| NONE | 0 | No fail-safe condition holds, or its action is `hold` |
| PENDING | 2 | A condition holds; its write has not yet been answered OK; the writer is still trying |
| APPLIED | 1 | A condition holds; its write was answered OK |
| FAILED | 3 | A condition holds; the writer stopped trying (8.13.4) and logged it; an alarm on 3 is phase 7's |

`<output>.failsafe` has a value per state (ruled 2026-11-23), so that
"still trying" (2) and "gave up" (3) differ before alarms exist.

| From | Event | To | What the writer does |
| --- | --- | --- | --- |
| NONE | A condition becomes true and its action is `safe` or `release` | PENDING | Sends the fail-safe write at the next boundary (8.13.4); journals the start |
| NONE | A condition becomes true and its action is `hold` | NONE | Nothing |
| PENDING | The write is answered OK | APPLIED | Journals the change |
| PENDING | The write times out, or the device is not usable (`CONNECTING`, `DEMOTED`, `REFUSING`) | PENDING | Sends again by the rules of 8.13.4 |
| PENDING | The write is refused `failsafe_max_refusals` times (CS, default 3), or a write limit is spent | FAILED | Stops writing; journals the change; logs it |
| APPLIED | The output's local channel goes away (GONE, 13.5; 0.42) | PENDING | Journals `level_unknown`: the level is no longer known; sends nothing while the channel is gone, then at once when it is open again, with no refusal counted |
| FAILED | Its local channel is opened again after it went away (a REOPEN that succeeded, 13.5; 0.51) | PENDING | Journals the change; its refusals start again, since the device may be a new one |
| PENDING | That reopen requested the output at its safe value, and the row's action is that value (0.51) | APPLIED | Journals `reopen`: the open was the row's write; sends nothing again |
| Any other | That reopen requested the output at its safe value (0.56) | The same | Journals `reopen`: the open set the level. NONE still claims nothing; a `release` is sent at the return; a row whose output ends (13.5) has its one write still |
| PENDING, APPLIED, FAILED | The condition ends (8.13.2) | NONE | Cancels any pending write at once; journals the change; writes nothing |
| PENDING, APPLIED, FAILED | The writer stops | (process ends) | `on_shutdown` applies first (8.13.1) |
| Any | The writer restarts or reattaches | NONE | Evaluates the conditions afresh after its attach, with the grace of 8.13.2 rule 3 |

- **Restart of the writer.** "No output is written until a request of this
  generation asks for it" (9.1) holds for commands. A fail-safe action is
  the one exception, and only once its condition is evaluated afresh after
  the attach and holds after the grace: a restart neither repeats an old
  action blindly nor forgets a condition that still holds.
- **Superseding.** The condition is evaluated before every fail-safe write
  and again by the worker right before the first byte (as the expiry of a
  request is, check 11). A request for the output that passed checks 2 to
  10 ends the condition before it is executed, so a fail-safe write never
  undoes a later accepted command within the superseding's hold (8.13.2).
- **Journal.** The first fail-safe write of a condition and every change of
  `<output>.failsafe` are journalled best-effort (8.13.5); repeats are not.

#### 8.13.4 Fail-safe writes and their repeats

Ruled by the product owner on 2026-11-23 (R-11). Repeats are an
exception to "no resend of a write" (8.9), for fail-safe actions only.

- A fail-safe write is a DIRECT write of an absolute value made by the
  writer itself, not a request: it has no requester, no request id and no
  result in a `result` queue.
- **Checks of 8.2 it passes:** 2 (a point of this driver with an output),
  3 (its kind has a safe action, 8.3), 4 (the configured value, finite and
  within the raw type), 8 (device state: never sent to a device that is
  `DISABLED`, `MISMATCH`, `DEMOTED` or `REFUSING`), 9 (write limits:
  counted like any write, 8.9), 11 (the connection is up; the condition is
  checked again right before the first byte).
- **Checks it skips:** 1 (it is not a queued request), 5 (mode: the
  condition itself reads the mode, 8.13.2), 6 (the local-panel input: a
  fail-safe action is not an AUTO command; a device in local control
  refuses it itself, and that refusal counts toward
  `failsafe_max_refusals`), 7 (a live selection of the output ends, and
  the fail-safe write goes ahead), 10 (the order queue: a fail-safe write
  that finds the queue full is sent at the next interval), and the audit
  record before the action (8.13.5).
- **Turn on the line** (ruled by the product owner on 2026-12-12, #147;
  D-283). An order to a failing target, a fail-safe write included, goes
  at the head of 6.2 step 3b, ahead of the failing polls and under its
  share, not ahead of every poll (step 2). Its target is failing when the
  order's own point (the output's feedback point, else its written point;
  a `READ_NOW`'s point) is COMM_FAIL, or, for a point never read (a `wo`
  output with no feedback), when its unit's failure count (7.4) is above
  0. COMM_FAIL on the device's other points does not hold it: a device
  with only a dead block among answering ones is not held. A held order
  waits in 3b at most `R` times the largest timeout of a failing request
  plus its own write timeout (5 s with the defaults), then goes as step 2.
  This keeps the bound under a stream of orders to failing targets: on a
  connected line each waits at most that much more than it would as step
  2, and held orders do not fill the order queue (2.4). The bound does not hold while the
  connection is closed. A held order whose unit's timeouts close a TCP connection
  waits through `CONNECTING` under the reconnect and expiry rules, as
  before this rule: it is sent after the reconnect once its device is
  `RUNNING`; it ends `REJECTED` `DEVICE_UNAVAILABLE`, unsent, when its turn
  comes while the device is `INITIALISING` (check 11; D-147), and
  `REJECTED` `COMM_FAIL` at its expiry when no connection comes (7.3). A
  fail-safe write that ends so is repeated by the rules below. Orders and
  fail-safe writes to answering targets keep step 2.
- **Repeats.** A write not answered OK is sent again after `failsafe_retry`
  (CS, default 5 s); after a timeout the interval doubles, up to 60 s; it
  is sent at once when the device or its connection returns (a probe or a
  `READ_NOW` recovers a demoted device, 8.14). No repeat goes to a device
  that is not usable (check 8): a dead device is demoted by its own count
  and gets its write when it recovers.
- **Timeouts.** A fail-safe write that times out closes the TCP connection
  abortively like any write (7.3): a safe value delivered late could undo a
  later accepted command. With the doubling interval and demotion, a dead
  unit behind a gateway costs at most `demote_after` such closes, and the
  other devices keep their state across each (R-17).
- **Refusals and budgets.** A REJECTED or DEVICE_ERROR answer counts as a
  refusal; after `failsafe_max_refusals` the state is FAILED. A write
  limit (`write_limits`, `storage: nvm`) is not bypassed: when its budget
  is spent the state is FAILED, so that a fail-safe action cannot use a
  device's flash budget in minutes, and an operator's later write is
  refused by the same limit (8.9).
- **At an orderly stop** the action is attempted within the stop budget
  (10); what is still PENDING then is logged and left to the device's
  fallback.
- "Done" is the write result OK only.

#### 8.13.5 A fail-safe action never waits for an audit record

Ruled by the product owner on 2026-11-23 (O-1, recorded in CS). It
qualifies "no audit, no action" for fail-safe actions only. The action is
taken; then an event record is posted best-effort by the main thread, the
one producer of the process's events queue (`events.drv-<protocol>`, or
`scada-io`'s, CS 12.3; from phase 5), to which the command thread and the
workers hand their records in-process. A refused post is counted
(`sys.proc.<process>.safe_unjournalled`) and logged. Reason: a safe state
on loss of control is the configured answer to a failure, and the audit
service being down is likely part of the same failure; reference 6.5
requires `scada-io` to apply it "when the control runtime's heartbeat
stops", and the phase 5 acceptance requires that "outputs reach safe state
when `scada-control` is killed". "No audit, no action" stays whole for
commands. It holds for local and remote outputs alike.

- After a driver restart or a generation change no output is written until
  a request of the new generation arrives (reference 14.4), except a local
  output's `at_start` (13.4) and a fail-safe condition that holds after the
  grace (8.13.3).

### 8.14 `READ_NOW`

Reads the target's point at the head of the channel's orders. It changes
nothing on the device: refused (`NOT_SUPPORTED`) for a point in a
`side_effect` or `exclusive` range, a point that only a chain of
companions reads (a value without its companion; D-183), or a `wo` point. Answered OK when the
device answered (outcomes `VALUE`, `NO_VALUE`, `ABSENT`, `DEVICE_INVALID`;
the tag says which), TIMEOUT when it was `COMM_FAIL`. It needs no mode check
and no selection; it is a request and needs its event record (TD 9.3).

On a demoted or refusing device (R-12; 0.19), a `READ_NOW` of a point
outside every `side_effect`, `exclusive` and `no_read` range is sent at
once as a probe, with the probe's timeout (7.4): a valid answer recovers
the device to `INITIALISING` (for a refusing device, an answer that is not
a refusal), so that an operator who restored a device need not wait up
to `backoff_max`. At most one such probe per device in 10 s; a further one
is refused `BUSY`.
Phase 2.

## 9. Generation change and restart

This section answers #84. **Review by a person** (restart behaviour).

### 9.1 After every attach

- Before a worker's first request, the framework writes every tag of each
  of its owners: value as stored, quality BAD, flag NOT_INIT,
  `source_time_ns` 0, except a tag restored from a retain file (RESTORED),
  which keeps its restored value until the device is read (TD 6.3).
  Diagnostic tags are written with their current values.
- Handles are resolved again.
- No output is written until a request of this generation asks for it
  (8.13).

### 9.2 Duties in a RETIRING generation

When the main thread learns that the generation is RETIRING
(`scada_tag_heartbeat` or `scada_tag_status` returns `SCADA_E_RETIRING`):

1. **New requests.** The command thread calls `scada_queue_next` on every
   `cmd` queue until it returns `SCADA_E_RETIRING`; the library answers
   ABORTED what is still queued (TD 9.5). Nothing new is dispatched.
2. **Taken and not started.** An order a worker has not started is returned
   unstarted and answered ABORTED with `NOT_STARTED`: it was not executed,
   and results are accepted in a RETIRING generation (TD 9.5).
3. **In flight.** An order the worker has started completes and is answered
   before detach, bounded by its deadline. A read in flight is abandoned at
   once (its points keep their values; on a serial line the worker then
   waits the quiet time, 7.2; R-14). A write in flight is never abandoned. A
   two-phase order (room) whose termination has not come when the drain
   budget (1 s, TD 11.3) ends is answered TIMEOUT `TIMEOUT_TERMINATION`.
   The driver never acts on a request after it detached: otherwise the
   operator gives the command again in the new generation and the output
   operates twice.
4. **Selections** end; a live native one gets the device's cancel when the
   device is connected.
5. **Refreshes** end (8.12).
6. The main thread pauses the workers at their next boundary and detaches,
   outside every cycle. A real-time thread never calls `scada_queue_next`
   (2.4).
7. **No answer across the change.** Every outcome carries the generation of
   its order. After the reattach the command thread drops, logs and counts
   (`sys.proc.<process>.stale_outcomes`) any outcome of an older generation;
   ids restart at 0 and could name a request of the new one.
8. **Reattach:** attach to `current`, load the expanded configuration of
   the new generation (B-12), resolve, the writes of 9.1, resume.
   Connections stay open unless the change altered the channel.
9. **Outputs** hold, or go to their configured behaviour (8.13), until they
   are written again in the new generation. Each writer measures the limit
   of reference 5.5 itself from the RETIRING it saw, and sends its `hold`
   outputs safe when the limit is exceeded (CS 13.5, G6). If `scada-tagd`
   hangs, no RETIRING comes, the old generation keeps running and nothing
   is made safe (control is not lost); `scada-conf` reports the apply
   incomplete (O-19). The writers of the new values are `scada-control` for AUTO
   and `scada-cmd` for operator commands (reference 5.5; #84). **Review by
   a person** (restart behaviour). Local outputs: 13.5, "A generation change
   with local outputs".

Steps 1 to 7 fit in the 1 s drain of TD 11.3 when every write deadline is at
most 1 s; a longer write delays the detach by its excess, and `scada-conf`
applies the limit of reference 5.5. Phase 2.

### 9.3 Driver restart

A driver that stopped has lost every selection and every order it held; the
library answers ABORTED what is still queued at its next attach (TD 9.2). A
request it took and did not answer is reported by its requester as failed
with its outcome unknown (TD 9.5). After the restart, 9.1 applies.

## 10. Process start, configuration and stop

The sequence of an apply, and what every service does at each step and on
a power cut, is CS 13; this section states the driver's part.

- **Configuration.** A driver loads only the expanded file of its process
  from the active version (CS 13); it never expands templates itself. The
  file carries the `config_hash` of its tag set. It publishes the
  `config_id` it runs in `sys.proc.<process>.config_id` and the outcome in
  `sys.proc.<process>.config_state` (CS 12.5). A state counts only
  together with its `config_id` (11.1).
- **Writing the pair** (CS 13.5, #289). When `config_id` changes, the
  driver writes `config_id` 0, then `config_state`, then the new
  `config_id`; a change of `config_state` alone, for the `config_id`
  already written, writes `config_state` alone (3, and 1 when the link
  switched back to the configuration it runs). At start, before any state,
  it writes `config_id` 0, so a previous life's `config_id` is gone before
  its state changes. `config_id` 0 is never a report. If a write of a
  change fails, the change ends there: a refused 0 leaves the old pair
  whole, a refused state leaves `config_id` at 0, which no reader counts;
  the next change writes the pair again from the 0. `scada-conf` reads the
  pair by the reader rule of CS 13.5.
- **Loading and compiling** (reading the expanded file, `configure`,
  `plan`) run on a thread of their own, never on the main thread that
  writes the heartbeat; the main thread only swaps the result in (3.2).
  So a tree whose check took seconds cannot stop the heartbeat at a reload
  (CS 13.3, "Load time").
- **A change of `active`.** The driver compares the new version's
  `config_hash` with its generation's:
  - equal: a live reload (12);
  - different: it changes nothing but `config_state`, which it sets to 3
    ("running the old configuration, waiting for the generation change"),
    keeping the old `config_id`; it keeps running and waits for RETIRING
    (9.2); after the reattach it loads the new file;
  - the same `config_id` as it runs (the link switched back after a refused
    generation change, CS 13.5): it writes `config_state` 1 and does
    nothing else.
  `config_state` 2 (refused) is for a real refusal of a file whose hash
  matches, never for a hash that belongs to the next generation.
- **A failure that passes is not a refusal** (#301), at the start and at a
  reload alike: a load that could not run now (an I/O error, no memory or
  no descriptor, a file that changed while it was read, out of memory in
  `configure` or `plan`), the framework's own allocation failures on the
  reload path, a loader that could not be started, a reload the command
  thread refuses because an earlier one is not yet taken back or a stop or
  a generation change is in progress, and a running file that cannot be
  held because the store's open met an I/O error or ran out of memory or
  descriptors, memory or descriptors ran out, or the file's open or read
  met an I/O error. The driver
  keeps `config_state` 0 with the `config_id` it loads, logs one NOTICE
  `driver-load-retrying` per reason, and tries the load again after the
  back-off (1 s, doubled up to 10 s); at a reload the running
  configuration stays meanwhile, and the retry is dropped when `active`
  moves (the new active version is loaded at once). So `scada-conf` sees
  no outcome and reports `incomplete` after 30 s, naming the driver, not
  `failed` (CS 13.6). A real refusal (a file the compile refuses, a damaged
  version, no matching version, a reload the plan refuses, a held running
  file of another `config_id`, a store that cannot be opened for any other
  reason, such as permissions, a missing path or a path that is not a
  directory) is state 2, at the first try or a retry.
  One case is not retried: a failure that passes after the detach of a
  reload through the memory bound (a load, or a start out of memory),
  where a retry would detach again at every back-off. The running
  configuration is loaded again from its held file; state 0 stays with the
  new `config_id` until the running configuration's start writes its own
  `config_id` with state 1; one NOTICE `driver-reload-not-applied` is
  logged; and the version is tried again only when `active` moves or at
  the next start. A start after the detach that fails for any other reason
  is a refusal.
- **A load that keeps failing** (0.32, #432). While such a failure lasts,
  the start's or a reload's retries, the reload not applied after the
  detach until `active` moves, and the start's idle on a store whose open
  meets an I/O error or exhaustion (below), the driver logs the WARNING
  `driver-load-failing` every 10 min and ends it with a NOTICE (11.3).
  Its service manager status text (`STATUS=`, as `systemctl status`
  shows it) then starts with `load failing since <UTC time>; `, the time
  of the first failure as `YYYY-MM-DDTHH:MM:SSZ`. No tag changes: the
  observer's `incomplete` (CS 13.6) and the records are what a reader
  sees.
- **scada-tagd down** (0.34, #502). The main thread asks the tag library
  whether `scada-tagd` is down (TD 10.1, `scada_tag_status` returning
  SCADA_E_TAGD_DOWN) at its heartbeat, at most once a second, and never
  on a worker's or the scan's path. While it is, the driver logs
  `driver-tagd-down` at once and every 10 min after, and `driver-tagd-back`
  when it is up again (11.3); its status text starts with
  `scada-tagd down since <UTC time>; `, before a failing load's prefix.
  A load at the start or after a reattach is never applied while
  `scada-tagd` is down: a result current in every other way is held, not
  dropped, judged again after each look, applied once `scada-tagd` is
  back, and dropped (`driver-load-dropped`) when a newer version became
  active meanwhile, whose load then starts. A live reload is applied,
  because the generation it runs in is unchanged. Nothing else waits for
  `scada-tagd`: the workers, the scan and the heartbeat go on.
- **A store present but unusable at the start** (0.32, #442). The driver
  opens the store before it attaches (it attaches only when the active
  version names its process). When that open fails:
  - for a link loop, a path too long, a component that is not a directory
    (FAILED_PRECONDITION) or no permission (PERMISSION_DENIED), a fault of
    the deployment that a retry does not mend, the driver attaches and
    refuses: `config_state` 2 with `config_id` 0, since no version was
    read, and `driver-config-refused` CASE `store_unusable` (11.3), the
    store's path and the errno's text in REASON. `config_id` 0 is never a
    report (CS 13.5), so `scada-conf` reports the apply `incomplete` after
    30 s, naming the driver with `config_state` 2, not `failed`, as for a
    damaged version read before the attach. It runs no channel, opens
    the store again every 5 s without logging, and once the store opens
    (or fails otherwise) starts again from the attach. When the generation
    has no table entry for the process, it idles as any process outside
    the table does (`driver-idle-not-in-table`);
  - for an I/O error or exhaustion (IO_ERROR, RESOURCE_EXHAUSTED), which
    may pass, it idles as before: no attach and no state, one WARNING
    `driver-idle-no-version` naming the store and the errno, a try every
    5 s, and the repeated WARNING of a load that keeps failing;
  - for a store that does not exist (NOT_FOUND) or any other status, it
    idles with that one WARNING and nothing repeated.
- **At attach** the driver loads the expanded file whose `config_hash`
  equals the generation's header: the active version's when it matches,
  otherwise the newest version not newer than the active one that carries
  that hash (CS 13.5). So a driver restarted between the switch of the link
  and the new generation runs the old file on the old generation. Only
  when no version carries the hash does it run no channel and report
  `config_state` 2.
- **Check mode.** The driver executable has a check mode (`--check`, CS
  13.1), run by `scada-conf` as a child process at validation: it reads the
  expanded file from descriptor 3 (standard input is `/dev/null`), runs
  `configure` and `plan` and reports, without attaching or opening any
  port, socket or device, under the limits CS 13.1 sets (no new
  privileges, no file writes, a process-group kill on time-out); its output
  is untrusted input to `scada-conf` (O-17). A tree it accepted is never
  refused by the build that checked it; after a driver update `scada-conf`
  checks the active version again as part of the update's health check
  (CS 13.1).
- **No entry.** A driver whose protocol has no channel in the active
  version (and `scada-io` with no channel) does not exit. It reports ready to the service manager, stays
  unattached and idle, watches `active`, and attaches when its first
  channel appears. "No channel" is as CS 13.7 states it on disk. While idle
  the main thread keeps sending the service manager's watchdog
  notification (as it does between detach and attach), it has no heartbeat
  and no tag (it is not in the tag set), and only the service manager shows
  it. Nothing has to start or stop it, and it cannot run into the restart
  limit.
- **Stop.** On a stop signal the main thread stops the command thread
  (requests still queued stay for the library to drain at the next attach,
  TD 9.2), applies `on_shutdown` (8.13), pauses the workers at their next
  boundary (a read in flight is abandoned, a write never; R-14), disconnects,
  detaches and exits, within a stop budget below the service manager's stop
  time (the installed unit sets both, #105).
- **The stop budget** of a frame protocol's channel is 2 s, plus each
  unit's (3.4) longest write list of more than one step, plus the
  channel's longest single-step write. A list or write counts each step's
  whole wait (`write_timeout`, its per-value part and the margin of 7.1)
  after the longest pacing that may hold it (6.4), and at most the longest
  request lifetime, 60 s, since no step waits past its order's expiry
  (8.7). The worker completes the units' lists in progress in turn, so
  those add up; of the single writes, one at most is on the wire. A
  disabled device or channel counts nothing. The stop budget must not
  exceed 62 s, which validation enforces with CF-645 (17.1); with the
  installed stop time of 65 s that leaves 3 s for the log and the exit.

## 11. Diagnostics and logging

### 11.1 System tags

The framework writes them; a protocol only reports counts and codes. Names
and types are generated by CS 12.5 by the rule below. Counters are UINT64
since attach; times INT64 ns UTC. States, `last_status` and
`points_absent` (a quality state: the points currently `ABSENT`) are
written when they change, and `requests_per_scan` with them; counters,
`last_ok_time` and averages at most once every 10 s (0.79, D-389): 300
devices at one request a second would otherwise put about 1,000 diagnostic
changes a second on the change rings, and at 10 s they put about 100. So
`last_ok_time` can lag the last valid answer by up to 10 s; nothing
depends on it at a finer grain (a device's health is its `state`). At the
stop, and with the first write of every signal (9.1), they are written at
once. At about 22 tags per device, 300 devices take
about 6,600 tags; CS counts them against `limits.max_tags`.

Per process, `sys.proc.<process>.<signal>`, owner the main thread:

| Signal | Type | Unit | Meaning |
| --- | --- | --- | --- |
| `realtime` | BOOL | | The process runs a real-time thread on the real-time tier (2.5) |
| `config_id` | UINT64 | | The first 64 bits of the `config_id` loaded (10) |
| `config_state` | INT64 | | 0 loading, 1 applied, 2 refused, 3 running the old configuration and waiting for the generation change (10, 12); read together with `config_id`: `scada-conf` counts a state only when it is paired with the `config_id` it is waiting for; written and read by the rules of CS 13.5 (10) |
| `stale_outcomes` | UINT64 | count | Outcomes of an older generation dropped (9.2) |
| `answers_dropped` | UINT64 | count | Results not posted by the request's expiry (8.8) |
| `safe_unjournalled` | UINT64 | count | Fail-safe actions whose event record was refused (8.13; phase 5) |
| `log_dropped` | UINT64 | count | Log records the workers' log queues dropped (11.3) |
| `regions_refused` | UINT64 | count | Regions of other processes this process could not map at their latest look (TD 3.3, `refused_now` of TD 2.2), each region once; written when it changes, read at every heartbeat of the main thread. Such a region reads as missing, so its process reads as down (8.2 check 5, 8.13.2; the owner's ruling on #308, D-271) |

Per channel, `sys.drv.<channel>.<signal>`, owner the channel's worker:

| Signal | Type | Unit | Meaning |
| --- | --- | --- | --- |
| `state` | INT64 | | 0 disconnected, 1 connecting, 2 connected |
| `connects` | UINT64 | count | Successful connects |
| `refused_connects` | UINT64 | count | Connections refused by the peer (3.5) |
| `secured` | BOOL | | The connection is authenticated and encrypted; false for every phase 2 channel (reference 13.3) |
| `period.<group>` | FLOAT64 | ms | Achieved period of each poll group, over its last 10 periods |
| `requests_per_s` | FLOAT64 | 1/s | Requests over the last 10 s |

Per device, `sys.dev.<device>.<signal>`, owner its channel's worker:

| Signal | Type | Unit | Meaning |
| --- | --- | --- | --- |
| `state` | INT64 | | 3.5 |
| `last_ok_time` | INT64 | ns UTC | Last valid answer |
| `requests` | UINT64 | count | Requests sent |
| `errors` | UINT64 | count | Requests answered with an error |
| `timeouts` | UINT64 | count | Requests without an answer |
| `response_ms` | FLOAT64 | ms | Average time to the first byte over the last 100 requests |
| `requests_per_scan` | UINT64 | count | Planned requests of one period of each poll group (6.3) |
| `pacing_limited` | BOOL | | A group misses its period because of pacing (6.4) |
| `last_status` | INT64 | | Last protocol error or exception code, raw |
| `exceptions` | UINT64 | count | Error answers with a protocol code |
| `refusals` | UINT64 | count | Busy, gateway and not-started answers |
| `sentinels` | UINT64 | count | `NO_VALUE` samples |
| `invalid` | UINT64 | count | `DEVICE_INVALID` samples, STRING samples over the decoded-text bound (5.1), and non-finite values without a marker |
| `points_absent` | UINT64 | count | Points currently `ABSENT` |
| `identity` | STRING | | Identity read (3.6), when the device has `identify` |
| `identity_ok` | BOOL | | Identity matched, likewise |
| `restarts` | UINT64 | count | Device restarts detected (7.6) |
| `selections_lost` | UINT64 | count | Native selections lost (8.6) |
| `last_command_stage` | INT64 | | 1 sent, 2 accepted, 3 completed (8.8) |
| `refresh_failures` | UINT64 | count | Phase 5, devices with a refreshed output (8.12) |

For a local channel (13; 0.36, D-344) the scan thread writes them, owner
`io.scan`, at the same rates and with no allocation: its counters,
`last_ok_time` and averages every 10 s, not every second, and its states,
`last_status` and `points_absent` as they change (0.79, D-389). `state` 2 once the
channel's open is taken over, else 0; `connects` the opens taken over;
`requests_per_s` from the `read_inputs`, `write_outputs` and
`set_safe_state` calls (0.44); every `period.<group>` is
the scan's achieved period over its last 10 completed `read_inputs` calls,
OK or failed, since a local channel gets the default poll groups and every
group is read at every scan (so it shows the scan keeping time while
`state` shows a failure). A device's `requests` and `errors` count those calls and
the failed ones, for a device with an input point; `last_ok_time` is the
last OK one; `response_ms` averages their durations; `requests_per_scan`
is 1 for a device with an input point, else 0; `last_status` is the failed
call's HAL status, by `HalStatus`'s number (13.5): 2 failed, 3 absent, 4
gone, 5 refused (0.76; #675; a cycle call never gives 5, since the
framework takes a REFUSED from one as FAILED). Each `write_outputs` or `set_safe_state` call is one
request of every device with a line in it, and one error of a device if any
of its lines was not written OK (0.44); `sentinels` and `invalid` count the samples so marked;
`points_absent` counts the device's points while its channel's open is
ABSENT, or while its channel is gone (13.5; 0.37), when `state` is 0
too. `refused_connects`, `timeouts`, `exceptions`, `refusals` and
`restarts` stay 0, `secured` and `pacing_limited` false; a local device has
no `identify`. A device or channel the configuration disables is written
once with every count 0 (#517).

The device's "connection state, last successful poll time, actual poll
period per group, request count, error count, timeout count and average
response time" of reference 6.3 are `state`, `last_ok_time`,
`period.<group>`, `requests`, `errors`, `timeouts` and `response_ms`.

### 11.2 What is not a tag

The raw quality of a protocol (room, #119), the plan's request ranges (the
log at configure), counts per exception code (the log:
`driver-device-exception`, 11.3; 0.28).

### 11.3 Logging

- No thread that writes a heartbeat or a tag writes to the journal: a send
  to the journal blocks when the journal daemon is slow (a slow flash write
  on a small unit), a blocked worker is a stall (2.6), and a blocked main
  thread stops the heartbeat, so that every tag of the process reads
  OWNER_DOWN and, for `scada-io`, local outputs go safe because logging was
  slow.
- Every thread pushes fixed-size records into a lock-free bounded queue of
  its own. A logger thread (the logger of `libscada-common`, D-26) drains
  them and writes the journal with a non-blocking send; a record it cannot
  send is dropped and counted (`log_dropped`). A full thread queue drops the
  record and counts it the same way, except a worker's device and channel
  records, which wait for room within the channel's budget (below). The push allocates nothing and makes
  no system call; it is the only logging path of every other thread, and it
  is allowed in `SCADA_RT` functions of a real-time thread.
- Each record has a fixed `MESSAGE_ID`, a level and named fields: device
  demoted, recovered, device refusing service (WARNING, on entering
  `REFUSING`), serving again (NOTICE, on leaving it), connection lost,
  connection refused, connection closed by the driver, identity mismatch, point absent (summary per connection),
  decoded text over the device's bound (once per device, 5.1),
  sample of another kind than the raw type (WARNING,
  `driver-sample-kind`: a VALUE sample of DEVICE whose kind was not its
  point's raw type, refused BAD (5.1); once per device, the first, with
  no COUNT; POINT the point, KIND the sample's kind and RAW_TYPE the
  point's raw type, each `bool`, `signed`, `unsigned`, `float`, `string`
  or `time`; 0.53, D-376),
  write echo mismatch (WARNING, `driver-write-echo-mismatch`: a write's
  answer decoded ECHO_MISMATCH, 2.2; SENT and ECHO give the address, value
  and quantity sent and echoed, of the latest one, and COUNT the device's
  mismatches the record stands for; 0.20),
  stale frame dropped (WARNING, `driver-stale-frame`: a frame
  `frame_state` called STALE, 2.2, dropped while a request of DEVICE
  waited; EXPECTED_UNIT is the unit id of that request, RECEIVED_UNIT
  the frame's `received_unit`, left out when it has none, of the latest
  one, and COUNT the device's dropped frames the record stands for, under
  the per-device rate limit; 0.26),
  side-effect read lost (WARNING, `driver-side-effect-lost`: a read of a
  `side_effect` range of DEVICE did not complete with a valid answer, on
  any framing: it timed out after it was sent whole, its answer was
  broken, a gateway forwarded it and its unit did not answer, or the
  connection or port closed after it was sent whole, so its flags may be
  lost, 7.3; TABLE is the range's
  address space as the protocol names it (`space_name`, 2.2), left out
  when the protocol names none; FIRST and LAST the lost request's first and
  last address, of the latest one; COUNT the device's losses the record
  stands for, under the per-device rate limit; 0.33, D-322),
  exception answered (WARNING, `driver-device-exception`: an answer with
  a protocol code (`raw` of 2.2 not 0) from DEVICE, on a read, a write or
  a probe, whatever it decoded to; CODE is that code in two
  upper-case hex digits, as annex A writes them (four for a code above
  FF), and COUNT the device's
  answers of that code the record stands for; under the rate limit per
  device and code: CODE is part of the key, as DEVICE is, so a summary
  gives it too. Every code counts, 04 included. The `exceptions` and
  `refusals` tags of 11.1 stay as they are: 06, 0A and 0B (busy, no path,
  target silent; annex A) appear in this record while those tags count
  them in `refusals`, not `exceptions`. Codes 01 to 0B have a limit each;
  every other code shares one per device: its record gives the code of
  its answer, and its summary the latest such code with the COUNT of all
  of them, so a summary of that limit can stand for several codes; it is
  under the channel's budget below, as every device and channel record
  is (0.30; its own bound per channel and its stop record of 0.28 are
  replaced); 0.28),
  serial port opened (NOTICE, `driver-serial-rs485`: once per open of a
  serial port, the RS-485 settings the driver read with TIOCGRS485 and
  never sets (7.2): CHANNEL, PORT the port's path (a path longer than a
  field, 96 bytes, is cut there and named whole in the message, `serial
  port opened: <path>`), RS485 `on` or `off`, and when `on`
  RTS_ON_SEND and RTS_AFTER_SEND, RTS's logical levels while and after
  sending, `1` or `0`, and DELAYS, `before <n> ms, after <m> ms`, as the
  kernel reports them (one field, as a record holds at most eight); when the port refuses the request (ENOTTY or
  EINVAL, as a pseudo-terminal or a port whose driver has no RS-485
  support) RS485 `not supported` with ERRNO; any other failure RS485
  `unknown` with ERRNO; ERRNO is `NAME: text` (such as `EIO:
  input/output error`) for ENOTTY, EINVAL, EIO, ENODEV, ENXIO, EPERM,
  EACCES and EBADF, else `errno <n>`; COUNT the opens it
  stands for. Under the rate limit below, the one record whose summary
  carries fields: a summary gives COUNT and the fields of the latest open;
  0.27),
  stall (with the channel, surviving the restart in the log), deadline
  overrun, reload refused, configuration loaded, output held (one per
  output whose commands check 3 refuses, at each start: the rules that
  hold it, R-22's with the action each would take, and for an output its
  protocol cannot write yet the protocol's reason; a fail-safe action or
  refresh of such an output is named as one that cannot be carried out,
  and so are its control-loss and late-change records and its record
  when a generation change removes it), channel not run (a
  channel the configuration enables but this build's protocol cannot run,
  with the protocol's reason; one record per such channel at each start
  and at each load that changes it; the channel is in `state` 0 as a
  disabled one is, 3.5; commands to its outputs are refused as for a
  disabled channel (CONFIG_MISMATCH)), fail-safe action taken,
  fail-safe action pending, fail-safe action unjournalled, slow I/O channel
  moved to the helper (13.1), regions refused (the main thread, once a
  second at most, for the rises of `regions_refused` its samples found since
  the last record: NOW, RISES, COUNT, the KIND, INDEX and ERRNO of the
  latest rise's refusal, and its REGION and PROCESS where the driver can
  name them; TD 2.2, D-271).
- `scada-io`'s records (13; 0.29), with their `MESSAGE_ID`, besides the
  common ones above, which name the local I/O records by what they say:
  - `io-scan-realtime`: the scan thread's start, once, outside the
    cycle: RT_PRIORITY and APPLIED; INFO when SCHED_FIFO was applied,
    WARNING with ERRNO (`EPERM`, `EINVAL` or `other`) when it was refused
    and slow calls are counted only (13.1).
  - The memory lock, once at the start, before the I/O HAL and any
    thread of the driver (2.5, 13.1; D-312, D-357; 0.43):
    `io-memory-locked` (INFO) when `mlockall` held; or
    `io-memory-lock-refused` (WARNING, ERRNO `ENOMEM`, `EPERM`, `EINVAL`
    or `other`) when it was refused and the scan runs in the fallback
    mode. Only after `io-memory-locked`, `io-locked-pages-movable`
    (WARNING, no fields) when `/proc/sys/vm/compact_unevictable_allowed`
    reads 1: the kernel's compaction can move locked pages, and the scan
    thread can then take a minor page fault. The file is read once, read
    only; a missing file or any other value logs nothing. None of the
    three stops the start.
  - The locked memory against RLIMIT_MEMLOCK (0.75; #107 107-e2b): looked
    at on the main thread after the lock and each time a configuration has
    been served (a start, a generation change's restart, a live reload).
    `io-memory-lock-near-limit` (WARNING, LOCKED_KIB, LIMIT_KIB) when the
    locked memory (VmLck) reaches 75 % of the limit, once; again only after
    it fell below 70 %. No limit, or a limit of 0, never warns.
  - The descriptors against RLIMIT_NOFILE (0.75; #107 107-e2b): the soft
    limit is raised to the hard one once at the start, or
    `io-files-not-raised` (WARNING, ERRNO). Each version is admitted when
    the most descriptors the process holds while serving it fit the soft
    limit; otherwise `io-files-short` (ERROR, ESTIMATE, LIMIT, FIRST `yes`
    or `no`), and the version is refused (`Hal::admit`, 13.5): the first
    ends the process with EXIT_LIMIT (5). `io-files-not-estimated`
    (WARNING): no memory for the estimate; the version is admitted.
  - `io-scan-retimed`: NOTICE, once per live re-time of the scan
    (13.1, 12; 0.31): OLD_PERIOD_NS and NEW_PERIOD_NS.
  - `io-iio-channel-not-opened` (WARNING, 0.57): an `iio` channel's open
    was FAILED or ABSENT (13.5, "The `iio` backend"): CHANNEL, REASON and,
    when the reason concerns points, POINTS; once per change of the reason
    and points, not per retry, and forgotten when the channel opens.
  - `io-simulated`: WARNING at every start, one per channel of
    `backend: simulator`, with CHANNEL: simulated, its inputs are not read
    from and its outputs are not written to hardware, so a command to one
    of its outputs reaches nothing (CS CW-664).
  - `io-channel-open`: a channel's open changed (13.5): CHANNEL, STATE
    and WAS, each `not tried`, `failed`, `absent`, `open`, `gone` or (0.76;
    #675) `refused`; INFO for `open`, ERROR for `refused`, whose message
    names the remedy (fix the configuration or the unit, then commit or
    restart `scada-io`), WARNING otherwise; once per change, not per retry.
    WAS is
    also `handed` (0.70): a channel taken over by a hand-over (13.5) logs
    STATE `open` WAS `handed`; nothing was opened on the hardware. A
    channel whose device went away (13.5; 0.37) is logged STATE `gone`
    (WARNING), and its return STATE `open` with WAS `gone` (or `failed`,
    if a reopen failed meanwhile) at NOTICE; the ABSENT retries between
    them are no change. These two carry EPISODES, and per channel and kind
    the first goes at once and then at most one summary per 10 s, without
    WAS, with the events it stands for, as `io-device-demoted`.
  - `io-channel-placement` (INFO, 0.38; BUS 0.68): once per OK open,
    CHANNEL, PLACEMENT (`scan` or `helper`), WHY (the `HalPlacement` reason
    of 13.5: `scan_explicit`, `helper_explicit`, `iio`, `auto_platform` or
    `auto_off_platform`; or `moved`, 0.69, for a channel 13.1's slow-call
    rule moved in this run of `scada-io`, placed on a helper whatever the
    reason), CALL_BOUND_NS (13.5, `placement`) and BUS (the `HalPlacement`
    bus of 13.5, what the call bound was derived from: `platform`, `i2c`,
    `spi`, `usb`, `other`, `unknown`, or `none` for a channel on no bus,
    such as the simulator's). The move itself is `io-channel-moved`'s. At
    a move that found no helper thread (13.1; D-410), a WARNING: CHANNEL,
    PLACEMENT `scan`, WHY `move_failed` (0.69: the channel did not move)
    and REASON, the cause: `out of memory` or `thread creation failed`.
  - `io-helper-started` (INFO, 0.38): a helper thread started, CHANNEL
    and THREAD.
  - `io-helper-stuck` (ERROR, 0.38; its fields 0.46): a helper given up on
    at a stop or a channel end (13.1): CHANNEL, CALL (the call it is in:
    `read_inputs`, `write_outputs`, `set_safe_state`, or `none` between
    calls), CALL_BOUND_NS, and WAITED_NS (the wait from its start); the
    process then ends with the stall's exit status.
  - `io-helper-stalled` (WARNING, 0.45): a helper's call in progress did
    not return within its channel's call bound plus 1 s of its start, and
    the scan treated it as failed calls (13.1): CHANNEL, CALL_BOUND_NS, and
    EPISODES, the stalls the record stands for. Per channel the first at
    once, then at most one summary per 10 s (D-148). The devices' return
    has no record of its own: `io-device-recovered` carries it.
  - `io-helper-realtime` (0.38): a helper's start, once, outside its
    cycle: CHANNEL, RT_PRIORITY and APPLIED; INFO when SCHED_FIFO was
    applied at the scan's priority minus 1; WARNING with REASON
    (`refused` with ERRNO `EPERM`, `EINVAL` or `other`; `clamped` when
    that priority would be below 1 or the scan's own; `scan-not-realtime`)
    when it runs under the normal scheduler (13.1).
  - `io-helper-unnamed` (WARNING, 0.38): a helper's thread name could not
    be set: CHANNEL and ERRNO. It stops nothing.
  - `io-channel-moved` (NOTICE, 0.38): a channel moved from the scan
    thread to a helper by 13.1's slow-call rule, under SCHED_FIFO:
    CHANNEL, SLOW_CALLS and CYCLES (the window: 3, and the cycles from the
    oldest of the three to the newest, 0.69), and THREAD. It lasts until
    `scada-io` restarts. Logged once per move, by the main thread when it
    gives the channel to its helper, after that helper's
    `io-helper-started`, with the same THREAD. THREAD is `none` when the
    generation ended first: the record is written before the helper has a
    name, the next generation places the channel, and its
    `io-helper-started` for the same CHANNEL names the thread (0.69;
    D-410).
  - `io-slow-calls` (WARNING, 0.38): a channel's HAL calls on the scan
    thread above 1 ms, counted and not moved (the normal scheduler, an
    explicit `every_cycle`, or a channel that serves an output, 0.69):
    CHANNEL, SLOW_CALLS and CYCLES since the last
    record, and MAX_US, the slowest of them in microseconds (0.62); per
    channel the first at once, then at most one summary per 10 s. Only
    the scan thread's calls: a helper's are never counted toward it. A
    channel whose rule is armed has no such record: its slow calls are
    13.1's window's, and its move `io-channel-moved`'s (0.69; D-410;
    0.62 logged them until the move was built).
  - `io-slow-call-move-refused` (NOTICE, 0.69; D-411): 13.1's slow-call
    rule held, under `SCHED_FIFO`, for a channel that serves an output,
    which is never moved: CHANNEL, and REASON `outputs`. Once per channel
    and generation; its slow calls stay `io-slow-calls`'.
  - `io-realtime-assumed` (WARNING, 0.62; D-410): once at the scan's
    start, no fields, when a test's command line armed 13.1's slow-call
    rule without `SCHED_FIFO` (`scada-drv-scan-test --assume-realtime`).
    No production program logs it.
  - `io-device-demoted` (WARNING) and `io-device-recovered` (NOTICE): a
    device of an open channel became DEMOTED after a failed HAL call, or
    RUNNING again (3.5, 13.5; 0.36): CHANNEL, DEVICE, and EPISODES, the
    demotions or returns the record stands for. The main thread looks at
    each heartbeat and limits them as the driver's device records (D-148):
    per device and kind, the first at once, then at most one summary per
    10 s carrying the events held since, so a device that flaps for ever
    writes at most two of each kind per 10 s, and the EPISODES of each kind
    add up to its events.
  - `io-sample-kind` (WARNING, 0.53): a VALUE sample whose kind was not
    its point's raw type, refused BAD (5.1; D-376), once per device, the
    first: CHANNEL, DEVICE, POINT, KIND and RAW_TYPE, as
    `driver-sample-kind`'s. The scan thread keeps the device's first one;
    the main thread logs it at its next look, and at a later look if the
    queue refuses it.
  - `io-failsafe`: a fail-safe action, a state change of the table, or a
    late or refused one (8.13.5): OUTPUT, EVENT, CONDITION, FROM and TO
    for a state change, CONTROL for a control loss, MONO_NS. EVENT
    `level_unknown` (WARNING, FROM `applied`, TO `pending`; 0.42): the
    output's channel went away, so the level its fail-safe write set is no
    longer known, and the write is sent again at the reopen (13.5). EVENT
    `reopen` (NOTICE; 0.51, for every such output since 0.56): the
    output's level was set by its channel's reopen, which requested it at
    its safe value (13.5). One record per output and reopen, FROM the
    row's state, TO `applied` where the open was the row's fail-safe
    write, else TO the same state (`none` in normal control). It is not
    rate-limited: a channel writes at most one return per reconnect
    back-off times its outputs with a safe value. EVENT `replaced`
    (NOTICE; 0.59): a hand-over requested the output's new line, a REPLACE
    or a new line, at its safe value by its `at_start` (13.5). One record
    per such output and hand-over, FROM and TO the row's state, which does
    not change.
    `uncontrolled` (NOTICE; 0.44): the output is no longer served and holds
    its level (8.13.1): OUTPUT, LEVEL.
  - `io-output-reconfigured` (INFO, CHANNEL, OUTPUT; 0.55): a hand-over
    reconfigured the output's line in place, at the level it held (13.5).
  - `io-channel-handover-failed` (WARNING, CHANNEL, REASON, COUNT; 0.55):
    `reconfigure_channel` answered FAILED, and the channel was closed and
    opened as a REOPEN (13.5). COUNT is the process's total of such
    fallbacks.
  - `io-channel-reopened` (NOTICE, CHANNEL, REASON; 0.59): a hand-over
    closed the channel and opened it as a REOPEN because its lines cannot
    be reconfigured (`reconfigures` false; 13.5): its backend changed under
    the same name, or does not reconfigure yet (`iio`), not a
    fallback, and not counted.
  - `io-outputs-not-served` (ERROR, CHANNEL, OUTPUT the first of them,
    REASON): a channel's outputs are not driven: at each start, one that
    this build does not run; at an open or a hand-over, one that needs a
    helper thread (13.1; 0.67), once per change of the reason, not at each
    retry; with REMEDY when the open is REFUSED (0.76; #675).
  - `io-outputs-bus-may-stall` (WARNING, CHANNEL, BUS as in
    `io-channel-placement`; 0.74): a channel with an output on an enabled
    device runs on the scan thread by an explicit `every_cycle`, and its
    chip is off the platform bus, or on a bus that could not be read. A
    hung bus then stalls the scan: the process exits as a stall, and the
    stop step takes every local output to its `on_shutdown`. Once per
    channel and configuration served, not at each reopen. CW-673 is its
    warning at validation.
  - `io-output-level-uncertain` (WARNING, CHANNEL, OUTPUT, LEVEL,
    EPISODES; 0.51): a local output's channel was opened again after it
    went away, with the output requested as it was (it has no safe value),
    so its level is not one this process set until its next OK write
    (13.5). LEVEL (0.64) is the line's level that the last such open found,
    `high` or `low`, or `unknown`. A START gives no record. Per output, the
    first at once and then at most one summary per 10 s, as
    `io-device-demoted`.
    `io-failsafe-unjournalled` (WARNING): COUNT and NEW records the full
    journal lost. The journal holds at least 64 records and four for each
    output (0.56), and the main thread moves them to its log queue only as
    far as that has room, the rest at its next look, so a reopen of every
    output at once loses none. At a stop or a channel end the wait for room
    is bounded, and the log queue may then drop records (0.56): the
    logger's own record "log records dropped: the queue was full", with
    QUEUE `main` and DROPPED above zero, may include `io-failsafe` records.
    After such a drop, the absence of an `io-failsafe` record is no proof
    that no fail-safe action happened. `io-hal-disagrees`: CHANNEL and STATE `start`
    (WARNING, a write was not written although the channel read usable)
    or `end` (NOTICE).
  - At the orderly stop (13.4): `io-failsafe-not-applied` (WARNING,
    OUTPUT): the output's `on_shutdown` write was not applied by the
    stop's bound; the stop step retries the write after the process
    exits, and its `io-safe-write-failed` (ERROR) is the final outcome.
    `io-failsafe-stop-failed` (ERROR, OUTPUT): the write ended FAILED,
    which only a spent write budget causes (8.9). It is final: the stop
    step skips every output with `write_limits` (D-274, D-275), so nothing
    retries it (0.29; WARNING before).
  - `io-failsafe-end-failed` (ERROR, OUTPUT): an output's `on_shutdown`
    write failed when its channel was ended without a process stop (a
    reload, a detach, or outputs removed at a generation change, 12, 9);
    `scada-io` keeps running and nothing retries it (0.29). Per output, the
    first at once, then one summary per 10 s with COUNT, the failures it
    stands for (0.44).
  - `io-output-uncontrolled` (WARNING, OUTPUT, LEVEL): nothing controls this
    output's line any more; LEVEL is the value last written OK, or `unknown`
    (8.13.1; 0.44). `io-served-not-compared` (INFO, REASON): at a start, the
    configuration last served could not be loaded, so outputs that are gone
    could not be told.
  - At a generation change (13.5; 0.44): `io-generation-read` (DURATION_MS;
    INFO, WARNING past half the bound): the time the new version's file
    took; `io-generation-unread` (ERROR, REASON `timeout`, `unreadable` or,
    0.75, `refused`, with DETAIL): it was not read in time, could not be
    used, or was not admitted, and every output takes its `on_shutdown`.
  - `io-running-not-recorded` (ERROR, REASON), at most once per 10 s:
    `scada-io` could not record its configuration for the stop step (13.4);
    no line is opened and no live reload applied until it can (0.39).
  - The stop step `scada-io-safe` (13.4): `io-safe-running-unusable`
    (ERROR, REASON `missing`, `refused`, `version` or `no_match`: the
    record of the configuration last served cannot be used; 0.39);
    `io-safe-loaded` (NOTICE, SOURCE `running`, `generation`, `active` or
    `no_file`), or `io-safe-not-loaded` (ERROR, CASE and REASON: no safe
    state was applied); per channel it could not serve, `io-safe-channel`
    (CHANNEL, STATE: `failed`, `refused` (0.76; #675) or `bound_passed`
    at ERROR, `absent` at WARNING from 0.42, since an absent channel is
    final and no failure);
    per output, `io-safe-not-carried-out` (WARNING, OUTPUT, REASON) and
    `io-safe-write-failed` (ERROR, OUTPUT, RESULT, also for each output of
    a channel it could not serve, but from 0.42 not for one of a channel
    that is absent); at the end,
    `io-safe-done` (NOTICE: WRITTEN, NOT_CARRIED_OUT,
    CHANNELS_NOT_SERVED, from 0.76 CHANNELS_REFUSED, those of them whose
    open answered REFUSED (#675), and from 0.42 CHANNELS_ABSENT, which
    CHANNELS_NOT_SERVED no longer counts).
- Device demoted, recovered, refusing service and serving again are each
  logged once per episode, so that neither a reconnect nor a refused probe
  repeats one (7.4; 0.19). A demoted device whose probe is answered with a
  refusal of service leaves `DEMOTED` without "recovered": that record
  comes with its first answer that is no refusal. If it enters `REFUSING`
  first, "refusing service" alone ends the demoted episode.
- Rate limit, the pattern of TD 10.1: the first record, then at most one
  summary per 10 s with a count, per `MESSAGE_ID` and key: the device, the
  channel for a connection record, the device and exception slot for
  `driver-device-exception`. A device that flaps every back-off period
  writes two records per period at most; absent points give one summary
  per connection, not one per point.
- Budget (0.30, D-314). The device, channel and exception records of a
  driver process are bounded so that it stays within journald's default
  rate limit of 10,000 records per 30 s per unit, past which journald
  drops the unit's records, unrelated ones too, while the sender sees
  success:
  - A process logs at most P = 750 of these records per 10 s, a constant,
    not a configuration key. It is shared out at each start: a channel's
    budget is B = max(1, ⌊750 / N⌋) records per window of 10 s, N the
    process's channels, disabled ones included. A window starts at the
    first look after the last one ended, so any 30 s holds at most 4
    windows of a channel.
  - Outside the budget: the main thread's records (start, ready, stop,
    "stopped", reload, generation change, watchdog, stall, configuration
    errors and the others of this list that are not a device or
    connection record) and the stop record below.
  - Two classes. A first record is the first of a period of its
    `MESSAGE_ID` and key: a change of state or a new event, with its
    details. A summary counts the events after it in the period. Each
    class goes oldest first: first records in the order they came,
    summaries in the order their periods ended. When both wait, they take
    turns: at B = 1, one window each in turn; at B > 1, ⌈B/2⌉ first
    records and ⌊B/2⌋ summaries a window. A class with nothing waiting
    leaves its share to the other, so neither starves the other.
  - Over the budget, or with the thread's queue full, a record waits and
    is not dropped. Events of the same kind and key join a waiting first
    record, which counts them in COUNT and gives the latest details when
    it goes. A summary goes as before, later.
  - A record that waited (every summary, and a first record that did not
    go when it came) gains `LAST_TIME_US`, the wall time of the latest
    event it stands for and of the details it gives, and, when COUNT is
    above 1, `FIRST_TIME_US`, the first one's: in µs since the epoch,
    journald's `__REALTIME_TIMESTAMP` unit. Each is a field while a record
    has one free (a record holds at most 8); else it is in the message,
    as "(first at <n> us)" or "(first at <n> us, last at <n> us)": an
    identity mismatch with its details gives its first time there, and
    `driver-serial-rs485` both, its fields being taken. A record that goes
    when it came is unchanged.
  - Delay: at B = 1 a first record waits one window of 10 s for each
    first record ahead of it, two while summaries wait too, and a summary
    likewise behind the summaries ahead of it; at B > 1 its class's share
    of a window goes at once. The last record's delay on one channel:

    | Case | B = 1 (N ≥ 750) | B = 2 (N = 300) | B = 75 (N = 10) |
    | --- | --- | --- | --- |
    | 247 devices demoted at once | about 41 min | about 21 min | about 40 s |
    | The same, with summaries waiting | about 82 min | about 41 min | about 70 s |
    | Every device, kind and code of a full channel at once (about 5,700 records) | about 15.8 h | about 7.9 h | about 13 min |

    The status tags (11.1) stay current throughout: only the journal is
    late.
  - Reload: a live reload keeps the channels one for one (12), so B is
    unchanged; the new configuration's log takes the old one's window
    over, so that a reload never starts a fresh window, and what the old
    log still holds becomes one `driver-held-at-stop` record with REASON
    `reload` (below), outside the budget, so that a reload loses no count:
    it goes at once when the queue has room, else as soon as it has, and
    the stop waits for room for it; a second reload before it goes adds
    to it. B is computed again at each start, the detach and reattach of
    12 included.
  - At the stop, what a channel still holds, first records and summaries
    of every kind, goes as one record, outside the budget:
    `driver-held-at-stop` (WARNING): CHANNEL, REASON (`stop`, or `reload`
    for the old log at a live reload), KINDS (how many kinds of record,
    the exception codes one kind), DEVICES (how many devices), RECORDS
    (first records and summaries folded), COUNT (all their events) and
    EXCEPTIONS (the exception answers among them), eight fields. Its
    message is "records held at the stop: " (or "reload: ") and the kinds'
    names in order (the name of `driver-side-effect-lost`'s kind is
    "side-effect lost"); a name that does not fit the message's 384 bytes
    is counted as ", and <n> more", never cut, and no count is lost. With
    the seventeen kinds of 0.33 every name fits: 377 bytes at the stop,
    379 at a reload. The eighteenth, `driver-sample-kind`'s "wrong sample
    kind" (0.53), does not: with every kind held, the last two names are
    counted, 368 bytes at the stop and 370 at a reload. It waits
    for room in the queue as the stop waits (D-148), a reload's record
    first; the last flush drops what is left and counts it in
    `log_dropped`.
  - Share of journald's limit, at most 4 windows in 30 s: at N ≤ 750,
    4 × 750 = 3,000 records in 30 s, 30 %; at the default N = 300
    (B = 2), 2,400, 24 %; at N = 1,000 (B = 1), 4,000, 40 %. A stop adds
    one record per channel, at most 1,000, 10 %; so does each live
    reload: at N = 1,000, five reloads within 30 s bring the driver to
    9,000 records, 90 %, and a sixth to the limit. Reloads are commits an
    operator makes, so they do not come in bursts of their own.
- A load that keeps failing (0.32, #432; 10). The main thread counts the
  failures that pass of one episode: from the first, at the start or at a
  reload, until a load applies, a load or reload is refused, or the start
  idles for a reason that is no failure (no active version, no file of
  the process, no table entry, a missing store). The retries count, as do
  the start's tries every 5 s on a store whose open meets an I/O error or
  exhaustion; a reload not applied after the detach counts once and its
  episode lasts until `active` moves.
  - `driver-load-failing` (WARNING), 10 min after the first failure and
    every 10 min after, while the episode lasts: CONFIG_ID and REASON of
    the latest failure (CONFIG_ID empty when no version was read), COUNT
    the failures so far, and FIRST_TIME_US the wall time of the first in
    microseconds since the epoch, the same in each record of the episode.
    It is outside the channels' budget, as every main-thread record is.
  - `driver-load-failing-ended` (NOTICE), at the end of an episode in
    which `driver-load-failing` was logged, and only then: OUTCOME
    `applied`, `refused` or `cleared` (the start idles for a reason that
    is no failure), COUNT and FIRST_TIME_US as above.
  - The first failure keeps its own records (`driver-load-retrying`,
    `driver-reload-not-applied`, `driver-idle-no-version`), once per
    reason as before; the episode adds only these two.
- scada-tagd down (0.34, #502; 10). An episode lasts from the first look
  that finds `scada-tagd` down to the first that finds it up.
  - `driver-tagd-down` (WARNING), at the look that first finds it down and
    every 10 min after while it stays down: FIRST_TIME_US, the wall time
    of that look in microseconds since the epoch, the same in each record
    of the episode, and DOWN_S, the whole seconds since it.
  - `driver-tagd-back` (NOTICE), at the end of an episode in which
    `driver-tagd-down` was logged, and only then: FIRST_TIME_US and DOWN_S
    as above.
  - At most one `driver-tagd-down` per 10 min across episodes: an episode
    that begins less than 10 min after the last one's WARNING logs its
    first then, if it still lasts, so a heartbeat that comes and goes
    gives at most one WARNING and one NOTICE per 10 min. Both are outside
    the channels' budget, as every main-thread record is.
- The CASE of `driver-config-refused` (0.32). A reader treats a value it
  does not know as a refusal.

  | CASE | When | CONFIG_ID |
  | --- | --- | --- |
  | `no_matching_version` | No version up to `active` carries the generation's `config_hash` (10, "At attach") | Empty |
  | `damaged_version` | The version's `meta.json` or file is missing or refused, or they disagree (CS 13.5) | The version's, when read |
  | `compile_refused` | The file was read and checked, and the compile refused it | The file's |
  | `store_unusable` | At the start, the store is present but unusable (10; 0.32) | Empty: no version was read; `config_id` is 0 |

## 12. Reload

A commit reaches the driver as a reload for changes that keep the tag set,
or as a generation change for changes that alter it (reference 5.5, 12.4).
The mechanism is CS 13: a service watches the active version and reports
through `config_id` and `config_state` (10); it is not the reload signal of
reference 5.5.

- The loader thread (10) runs `configure` and `plan` on the new
  configuration aside and builds the new `CompiledConfig`; the main thread
  swaps it as in 3.2. Only the
  compiled objects are swapped. The run-time objects, matched by name, are
  kept: the connection and the worker thread (the tag owner), demotion
  counts and device states, which requests are failing (6.2 step 3b; reset
  for a device whose plan changed), STALE timers, a counter's previous value,
  `DeviceState` and `ChannelState`, diagnostic counters. The table below
  says what a change resets. A refusal
  leaves the running configuration in force and is logged at ERROR; since
  `scada-conf` ran the same `configure` through the check mode at
  validation, it is a fault. A failure that passes is not a refusal: the
  running configuration stays, `config_state` stays 0, and the reload is
  tried again after the back-off (10).
- Reload completes within 2 s (reference 15.2, conformance test 31).

| Change | Applied | Effect |
| --- | --- | --- |
| Poll period or priority; device timeout, retries, pacing, keep-alive; scaling; markers; `max_age`; read rules | Live | At the next boundary; selections kept |
| A device's addresses, encoding or identity (a site map that keeps the tag set) | Live, that device | It goes `INITIALISING`; its points NOT_INIT until read; its selections end |
| An output's encoding, limits, select model, timeout, refresh, rate limits, fail-safe keys | Live, that output | Its selection and refresh end |
| An output's area authority (`local_blocks_auto`, the panel input or its `active` value; CS 7.1, 13.3) | Live, that output; AUTO only | At the swap, the AUTO selections and refreshes that the new entry would refuse (check 6 under it) end; OPERATOR and REMOTE selections are unaffected. A queued AUTO order is not ended by the reload: R-21 checks it under the new entry at its first byte. Each thread takes the new entry at its own boundary. A new panel input tag is resolved before the swap and fails closed until it reads GOOD (R-23) |
| A channel's address, port, serial settings | Live, that channel | It reconnects; its selections end |
| A device with an output disabled (0.44; #528) | The detach and reattach, as for a channel below | Its outputs end first: a local one by 13.5; for a protocol driver as at a stop of the writer (8.13.1) |
| Any other device enabled or disabled | Live, that device | Disabled: its selections end, its points are written BAD with NOT_INIT and `state` 0; enabled: `CONNECTING`. Its tags exist either way |
| `scada-io`'s scan period alone (`process_settings.scan_period`, CS 13.3; D-317) | Live, the scan thread (a re-time, 13.1) | At a cycle boundary through the swap: the next wake is the last plus the new period, with no skipped cycle and no burst. The straddling cycle's watchdog is 3 × max(old, new) + 1 s. No channel ends, no line moves, nothing is written. Fail-safe and order states, tag values, qualities and flags carry over. Logged at NOTICE (`io-scan-retimed`) |
| A channel enabled or disabled, or one a protocol can no longer run or now can (`not_run`, 11.3) | The detach and reattach (the owner's (b); D-222) | Its worker's loop changes (an engine or none), which a live reload does not carry: the running configuration is detached and the new one attached, and every channel starts again (9.1), an unaltered one on its kept connection (D-226). Disabled: it is never connected, its points are written BAD with NOT_INIT and `state` 0; enabled: `CONNECTING`. Its tags exist either way |
| Any change of `scada-io`'s file that keeps the tag set, the rows above that name the detach included (0.55; D-404) | Live, by the hand-over of 13.5: no detach | The orders in flight are answered first, as at a generation change. An output that is gone or whose line is REPLACE ends by its `on_shutdown`; a new or REPLACE line is requested by its `at_start`; every other line is kept, unwritten. An output's fail-safe row is carried whole (its condition, attempts, refusals and journal state); one APPLIED at a safe value or action that changed goes back to PENDING and the new value is written once, journalled. The attach grace does not start again. A selection or refresh on an output whose keys changed ends; one on an output not changed is kept |
| Points, devices or channels added or removed; a tag type changed | Generation change | Section 9 |
| The protocol's code or the framework's version | Process restart | 9.3 |

## 13. Local I/O (`scada-io`)

Decision D-97. `scada-io` uses the same framework for threads, tags,
commands, diagnostics, reload and the generation change; its hardware
interface is the HAL of reference 6.5, not a frame protocol. The keys are
CS annex B.

### 13.1 Backends and threads

- Backends: `simulator`, `gpio` (the GPIO character device), `iio`
  (industrial I/O), compiled in and chosen per channel (D-81). GPIO lines
  by chip label and line name or offset, never by `gpiochipN`; IIO channels
  by device name and channel name, never by `iio:deviceN`; no paths in
  configuration. The backend resolves names at start.
- The HAL has the four exchange calls of reference 6.5:
  `describe_channels` (main thread, at configure), `read_inputs` and
  `write_outputs` (the scan thread or a helper, below), and
  `set_safe_state` (the same, and the stop step of 13.4). Around them are
  two lifecycle calls outside the cycle, `open_channel` and `close_channel`
  (13.5; 19, difference 17).
- Threads: main (owner `io`, CS 12.3), command (consumes `cmd.io.*`), the
  logger (11.3), one scan thread (owner `io.scan`), real-time under
  `SCHED_FIFO` with locked memory when the tier is available (reference
  4.3), at the fastest control task period (default 10 ms), and helper
  threads for slow channels.
- **The scan period** (D-317; the product owner's rulings on #107:
  option A, and the cap at 100 ms). `scada-io` reads it from `process_settings.scan_period` of its
  expanded file (CS 13.3).
  - Validation computes it: the shortest period of the tree's control
    tasks capped at 100 ms, and 10 ms when the tree has no task. So it is
    always 10 ms to 100 ms, and a control task slower than 100 ms runs
    less often than the scan.
  - No command-line option, build setting or default in `scada-io` sets
    it.
  - A file without it, with it outside the form `[1-9][0-9]*ms`, or
    outside 10 ms to 100 ms, is a file the loader refuses (10), and the
    process keeps running. At a start no channel runs and `config_state`
    is 2. At a reload the refusal comes at the load, and the running
    configuration stays in force (12, conformance test 31): its scan
    goes on at its period, and no line is released.
  - The scan thread's watchdog below counts in this period.
  - **A live re-time** (the lead's ruling on the review of PR 488, with
    the SCADA reviewer). A change of the period alone is a reload, and
    `scada-io` carries it live (12), never by a detach and reattach. Both
    periods are within 10 ms to 100 ms, so a re-time changes the period
    by a factor of 10 at most:
    - The new period comes in at a cycle boundary, through the reload's
      swap (3.2). The next wake is the last wake plus the new period:
      no cycle is skipped, and missed cycles are not caught up in a
      burst. No channel ends, no line is released or requested, and
      nothing is written for the change.
    - The watchdog: the cycle that straddles the change is allowed 3 ×
      max(old, new) + 1 s. From the first full cycle at the new period,
      the new period's 3 periods plus 1 s apply. A change either way
      (10 ms to 100 ms, or 100 ms to 10 ms) never trips a false stall.
    - Control-loss, fail-safe and STALE timings are durations in real
      time, never counts of cycles; only how finely the scan sees them
      changes. Pending fail-safe writes, orders in flight and the states
      of the fail-safe table carry over. Tag values, qualities and flags
      carry over, with no reset to NOT_INIT.
    - Anything kept per sample over time uses the time between samples,
      not the period: the first-order filter of an analog input (CS annex
      B, `filter`) takes the actual interval between samples into its
      coefficient (or computes it again at the swap), and a debounce is a
      duration, not a count of cycles. So a filtered value stays
      continuous across the change. The slow-call rule below counts
      cycles (3 in 1,000), so its window lasts 1,000 periods of
      whichever period runs.
    - The re-time is logged once at NOTICE, `io-scan-retimed`, with
      `OLD_PERIOD_NS` and `NEW_PERIOD_NS`.
- **Which calls are on the scan thread.** The kernel does not report
  whether a GPIO chip sleeps or how long an IIO conversion takes, so the
  default (`scan: auto`, CS annex B) is chosen at run time; an explicit
  `every_cycle` is warned (CW-660):
  - GPIO whose chip and every ancestor device are on the platform bus (a
    memory-mapped controller): on the scan thread;
  - any other GPIO (an I2C or SPI expander, also one under a
    multi-function device, sleeps on the bus with the adapter's timeout): a
    helper thread;
  - every IIO channel: a helper thread in phase 2.

  The backend answers which of these applies to a channel, and the
  longest one of its HAL calls may take there (its call bound), through
  `placement` (13.5; 0.38), on the main thread after each OK
  `open_channel`. The framework logs each placement with its reason and
  its bus (`io-channel-placement`, 11.3) and hands the state to the scan
  thread or to the channel's helper accordingly. Where the open cannot
  read what the bound derives from, as for a GPIO chip off the platform
  bus (an I2C adapter's timeout has no file, and the transfers of one
  call are the chip driver's), the call bound is the cap below (0.68): a
  call the kernel lets run longer is then a stall before the kernel gives
  up, and its late result is still applied. A backend reports a smaller
  bound only once it is known never to fall below what the kernel can
  take. A call bound above 5 s
  (`MAX_CALL_BOUND_NS`) fails the open: the framework closes the state and
  the channel is FAILED, with a reason naming the bound and the cap, and
  retried at its back-off as any FAILED open (13.5). So a helper's wait
  at a stop is at most 11 s (2 × 5 s + 1 s, below).
- **Slow calls on the scan thread.** A HAL call that takes longer than 1 ms
  is counted. Under `SCHED_FIFO`, 3 such calls in 1,000 cycles move the
  channel to a helper until `scada-io` next starts, with a log record
  (`io-channel-moved`, 11.3; the channel's state stays open, 0.69); under
  the normal scheduler (the fallback mode, every test runner) and for an
  explicit `every_cycle`, they are counted and alarmed (`io-slow-calls`,
  11.3), never moved, so that one preemption does not change the behaviour
  of a tree (0.62; D-410). A channel that serves an output (an enabled,
  run channel with an enabled device that has one) is never moved either:
  its slow calls are counted and alarmed the same way, and a held rule is
  logged once as a refusal (`io-slow-call-move-refused`, 11.3; 0.69,
  D-411), so that no output runs on a helper before D-355's and D-359's
  conditions for one are met:
  - Each call counts, two in one cycle as two, of any of the three calls
    (`read_inputs`, `write_outputs`, `set_safe_state`), on a channel the
    scan thread serves; a helper's calls are not counted toward it.
  - The rule holds when the oldest of the last 3 slow calls is within
    1,000 scan cycles of the newest (999 cycles apart at most): a window
    that slides with each slow call.
  - A test can arm the rule without `SCHED_FIFO` (D-410); no production
    command line can, and the scheduling itself is not changed:
    `io-scan-realtime` and the system tags report the real policy, and
    `io-realtime-assumed` (11.3) is logged.
  - The move (0.69; D-410). At the end of the cycle the rule holds in, the
    scan thread makes no further HAL call on the channel and marks it
    moving. The main thread, at its next poll of the local channels, gives
    the open state to the channel's helper, starting it if needed; that
    poll comes at most one heartbeat period later (100 ms by default),
    during a stop or a channel end too. The scan takes the channel up on
    the helper at its next cycle. It is not a reopen and not a take-over:
    no `close_channel` or `open_channel`, the devices keep their state and
    epoch, the points their states, and `sys.drv.<channel>.state` stays 1
    (open).
  - While the channel moves, its inputs are not read (a STALE time runs
    on). Its orders and READ_NOWs wait for the helper's first exchange,
    and each still ends at its own expiry. Its fail-safe rows are evaluated
    every cycle: a write that falls due goes at the helper's first
    exchange, and is journalled once.
  - A moved channel stays on a helper until `scada-io` restarts: each
    later open, after a GONE, a reload or a generation change, places it on
    a helper whatever `placement` answers (13.5), with the placement's call
    bound, logged `io-channel-placement` WHY `moved`. A channel still
    moving when its generation ends is placed so by the next generation.
  - If no helper thread can be had, the channel stays on the scan thread,
    is not moved again until the next generation (a reload, a generation
    change or a restart), which retries the move, and the rule's failure
    is logged (`io-channel-placement`, WARNING, WHY `move_failed`, REASON
    naming the cause).

  Validation never depends on the hardware present: whether a chip exists
  is a run-time state of the channel (CS B.1).
- A helper reads and writes its channels at their own period and hands
  samples to the scan thread through the bounded queue of 2.7; orders and
  safe states of those channels go through the helper too, one helper cycle
  later. A helper never writes a tag, and takes no lock the scan thread
  takes.
- **A helper serves no output** (0.67; D-411), for want of the rules for a
  write in flight and at the stop (D-355). A channel with an output on an
  enabled device that needs a helper is not served: with `scan: helper` it is
  known from the configuration; with `scan: auto` it depends on the chip's
  bus, known on the unit only, and the backend answers REFUSED (0.76; #675;
  FAILED before it) at the open, before it requests any line, and at the
  first half of a hand-over, before it releases any; FAILED where the bus is
  not known because a read of the system file system failed, which a retry
  may get past. It is logged `io-outputs-not-served` (11.3). An explicit
  `every_cycle` is taken as given.
- Phase 2 reads single values. IIO analog outputs and buffered capture are
  reserved (CS annex B).
- Digital inputs: debounce (CS), in the kernel where the controller
  supports it, else in the decode. Analog: scaling, clamping and a filter
  time constant (reference 6.5), in the decode.
- The channel watchdog of 2.6 applies to the scan thread: a scan thread
  that does not complete a cycle for 3 periods plus 1 s ends the process,
  and the stop step (13.4) applies the safe states. A helper has a progress
  counter too. A helper whose call in progress has not returned within
  its channel's call bound (13.5, `placement`) plus 1 s of its start is
  treated as failed calls (3.5, 13.5; 0.38, the committee's ruling of
  2026-12-24 under the product owner's delegation; measured per call in
  0.45, since one request may hold three calls in turn), once per request,
  without ending the process; it is logged `io-helper-stalled` (11.3):
  - the channel's inputs go BAD with COMM_FAIL;
  - its devices go DEMOTED with a new epoch, so check 8 refuses requests
    to them with DEVICE_UNAVAILABLE (13.2);
  - its fail-safe writes stay PENDING (8.13), and the stall does not
    count toward `failsafe_max_refusals`;
  - a late result is applied with its own times and counts by what it
    says, and the devices are RUNNING again after 10 OK `read_inputs`
    calls in a row; a late result with a call that answered GONE ends the
    channel (13.5; 0.60, D-406).
- **A helper stuck at a stop or a channel end** (0.38; the product
  owner's ruling of 2026-12-24 on #107, C2). An orderly stop, and a
  reload or generation change that ends a helper's channel, wait for the
  helper to return, per call (0.46): a helper whose call in progress has
  not returned within its channel's call bound plus 1 s of its start is
  given up on, and none is waited for longer than twice its call bound
  plus 1 s from the start of the wait (so at most 11 s, all helpers waited
  for together). Once asked to stop, a helper finishes the call it is in,
  makes no `read_inputs`, and makes only the `set_safe_state` and
  `write_outputs` the stop's rows need. Given up on, it makes no further
  call and publishes nothing after the call it is in; the process logs
  `io-helper-stuck` (ERROR, 11.3) and ends with the stall's exit status
  (2.6) without running destructors, and the stop step (13.4) applies the
  safe states:
  - the stuck channel's fail-safe rows still PENDING are journalled
    NOT_APPLIED (8.13.5), and its channel is not closed;
  - a channel state a helper still holds is never freed or closed by
    another thread;
  - a thread blocked in the kernel ends only when its call returns, so
    the process finishes exiting only then. The stop step retries a line
    still held, or a bus still blocked, within its 5 s bound, and the
    unit's stop timeout covers the whole budget (#107).
- Thread stacks: 256 KiB for the scan thread and helpers, a build setting
  (larger under the sanitizer builds); with locked memory every stack is
  locked whole, so no thread of `scada-io` keeps the 8 MiB default. The
  installed unit sets the locked-memory limit for them (#107).

### 13.2 Commands

Requests reach the scan thread as orders (2.4) and are written by
`write_outputs` at the next cycle (or by the helper, one helper cycle
later); the checks of 8.2 apply, with check 8 reading the channel state. A
local output is never refreshed. A device of an open channel whose HAL call
failed is DEMOTED (3.5, 0.36): check 8 refuses requests to it with
DEVICE_UNAVAILABLE, and an order taken before the change is refused at its
execution, since the device's epoch moved. An order already written keeps
the result of its own write. A `READ_NOW` to a DEMOTED local device passes
check 8, as 8.2 lets it for any demoted device, and is answered after the
channel's next scan read: OK if that read succeeds, TIMEOUT `NO_RESPONSE`
if it fails (the read's outcome is COMM_FAIL, 8.14). It sends nothing of
its own, the scan reads every cycle anyway, so 8.14's limit of one probe
per device in 10 s does not apply.

A local write whose result is UNKNOWN (13.5):

- the order answers TIMEOUT `NO_RESPONSE`;
- the target's tag goes BAD with COMM_FAIL and keeps its last value until
  a later write settles it. A local output is never read back.

### 13.3 System calls of the scan thread

While the channels are open and inside a cycle, the scan thread makes only:

| Call | Why | Bound |
| --- | --- | --- |
| GPIO line request `ioctl`s: get values, set values | `read_inputs`, `write_outputs`, `set_safe_state` | Memory-mapped controller: microseconds; above 1 ms the channel moves to a helper (13.1) |
| `read` of the order eventfd | Clear the order signal | Non-blocking; one per channel per cycle |
| `write` of 8 bytes to the command thread's eventfd (opened with `EFD_NONBLOCK`) | Wake the command thread for the outcomes of the cycle | Non-blocking. At most one per cycle, and only when the cycle posted an outcome, after the last outcome is stored. `EAGAIN` (the counter is full) means the eventfd is already readable, so it is not retried. |
| `clock_nanosleep` to the next cycle | The cycle | The period |
| `clock_gettime` | Times | vDSO; a system call only on the clock sources of TD 13.1, which reports it |
| `futex` (`FUTEX_WAKE`), through `scada_tag_notify_wake` (TD 8.4; D-331) | Wake the consumers of the rings the cycle wrote, and the waiters on `cycle_seq` | Non-blocking. Once per cycle, after the last channel: one per ring written since the previous wake, and one for the cycle (2.5) |

Opening lines, reload and detach run outside the cycle.

### 13.4 Outputs at start, stop and crash

- **Start.** A GPIO line requested as an output must be given a level in
  the request. Each output has `at_start: hold | safe` (CS): `hold`
  requests the line without changing its direction or level, reads the
  level found, and keeps it; `safe` requests it at its safe state. On the
  first boot, `hold` turns a line that was a floating input into an output
  driven at the level read. Reference 14.4's "outputs are not driven until
  the control runtime has run one full cycle" is met by `hold`.
- **Loss of `scada-control`.** After `on_control_loss.after` an output in
  AUTO goes to its `on_control_loss` action (8.13; default `safe`), applied
  unconditionally and journalled best-effort. The safe state is the
  output's `safe_state` (CS 7.2), applied without `scada-cmd` running.
- **Orderly stop.** `on_shutdown` (default `safe`, 8.13), then the lines
  are released. A channel served by a helper is waited for at most its
  call bound plus 1 s; a helper stuck past it ends the process as 13.1
  says, and the stop step applies its safe states.
- **Crash.** The kernel releases a GPIO line when its descriptor closes and
  promises no level afterwards; most controllers keep the last level, some
  do not. The process that died cannot apply a safe state. The install tree
  provides a small stop step (`scada-io-safe`), run by the service manager
  after every stop of `scada-io`: a crash, an orderly stop (where it
  repeats what the stop did) and a failed start. It reads the expanded
  file of the configuration `scada-io` last served (below); requests the
  lines of outputs whose `on_shutdown` is `safe` or `release`; writes that
  value; and releases them. The line of any other output is not requested
  (0.64): one that a reset left as an input stays an input. The step opens a
  channel only if it has something to write (0.67): one with inputs only, or
  whose outputs are all left as found, is not opened, costs none of the
  step's bound, and is neither absent nor not served. It does not run
  on a power cut, a kernel fault
  or a watchdog reset, which are the hardware default's cases (CS B.4).
- **The configuration last served** (0.39). `scada-io` records its
  `config_id`, `config_hash` and generation in a file in its runtime
  directory, replaced atomically before it opens any line under that
  configuration; if it cannot be written, no line is opened. A reload
  applied live, with the lines open (12), replaces the record before
  anything of the new version takes effect, an output's fail-safe keys
  (`on_shutdown`, the safe values) included: after a crash between the two
  the step applies the new version's values. If the record cannot be
  written, nothing of the reload takes effect and the running version's
  keys stay in force: a failure that passes, so the reload is tried again
  after the back-off, with `config_state` still 0 (10, 12). If the file is
  missing or not usable, the step logs that at ERROR and reads the expanded file whose
  `config_hash` is the current generation's (still in `/dev/shm` after a
  crash), or the active version's when there is no generation. If the
  configuration recorded cannot be loaded, the step writes nothing.
- **The step's bound and exit status** (0.39). The step ends within 5 s.
  Until then it tries again a channel whose lines another process still
  holds (`EBUSY`) and a write that a blocked bus did not take; a refused
  write and an absent device are final, and so is an open answered REFUSED
  (0.76; #675), which no retry can change: such a channel fails the step at
  once instead of after the whole bound. It exits 0 when `scada-io` has no
  channel or every write was made, and with a failure status when no
  configuration could be loaded (`io-safe-not-loaded`) or an output could
  not be written (`io-safe-write-failed`), so that the service manager
  shows the step as failed. Each output of a channel that could not be
  opened or begun counts as not written, with its own
  `io-safe-write-failed`; not one of an absent channel, which has no line
  on the unit to drive and is no failure (0.42; D-351). An output the step is designed not to write does
  not fail it: one whose `on_shutdown` is `hold`, and one its backend holds
  or with `write_limits` (`io-safe-not-carried-out`).
- **After the step.** Once the step releases a line, nothing is promised:
  the safe state holds only on controllers that keep the last level of a
  released line. That is a **deployment requirement** of local outputs
  (the install documentation of #107 names it), or the board must hold its
  outputs by hardware (O-20).
- **Crash safety.** The kernel leaves a released GPIO line's level
  undefined, and a crash releases every line at once; the stop step can act
  only after that release. Crash safety of a local output therefore rests
  on the hardware: a pull resistor to its safe level, or an external
  watchdog. That is the deployment requirement of "After the step".
- **A hung system** is the hardware watchdog's, and outputs go to the
  hardware default (reference 14.4).

Phase 2 (#107).

### 13.5 The HAL interface (new in 0.14)

C++ of `libscada-driver` (`scada/driver/hal.h`), as 2.2 is for a frame
protocol. Every function is `noexcept` and `const`, so the HAL object holds
no mutable state. No exception crosses the interface in either direction
(2.2). Every override of a `SCADA_RT` call repeats `SCADA_RT` (2.2).
`describe_channels` never opens a device.

- **System calls.** `read_inputs`, `write_outputs` and `set_safe_state` are
  the only calls of the scan cycle that reach the hardware (13.3). Each
  makes only non-blocking system calls on descriptors `open_channel`
  opened; none opens or closes a descriptor or allocates.
- **Time.** "Microseconds" holds for GPIO lines on a memory-mapped
  controller only. An I2C or SPI device, behind GPIO or IIO, can block in
  the kernel for milliseconds, so such a backend runs on a helper (13.1)
  with a bound per call, the call bound that `placement` reports, and
  past it the stall rule of 13.1 applies.
  `set_safe_state` cannot overtake a transfer hung in the kernel: a
  fail-safe write to a channel whose helper is stuck stays PENDING until
  the transfer returns or the helper is ended.

```cpp
namespace scada::driver {

// `at_start` of an output (13.4), in CompiledOutput::fail_safe. LEVEL is
// never compiled from a file: the framework sets it, with `start_level`, a
// RawValue as in HalWrite, for the open that follows a generation change
// (below; 0.44).
// NOT_REQUESTED (0.64; D-411) is the stop step's alone: the line is not
// looked for, not requested and not written, as a disabled device's.
enum class AtStart : std::uint8_t {
    NOT_COMPILED = 0,
    HOLD,
    SAFE,
    LEVEL,
    NOT_REQUESTED
};

// The level found on an output's line, as a HalWrite's (0.64; D-411).
enum class LineLevel : std::uint8_t { NOT_KNOWN = 0, LOW, HIGH };

// The outcome of a HAL call for one channel.
enum class HalStatus : std::uint8_t {
    OK = 1,  // every line was read or written
    FAILED,  // the channel is not usable now: EBUSY, EIO and every other
             // error; retried at the channel's back-off
    ABSENT,  // a chip, line or IIO channel named is not on the unit (CS
             // B.1): ENOENT or ENODEV; from open_channel only; retried by
             // the main thread at the channel's maximum back-off, outside
             // the cycle, so a device plugged back in is found again; logged
             // once per change between ABSENT and present, not per retry
    GONE     // the channel's open state no longer exists: its device went
             // away after the open (ENODEV on a line request whose chip was
             // unplugged); from read_inputs (0.37), write_outputs or
             // set_safe_state (0.42), never from open_channel; the channel
             // is ended at once and opened again as ABSENT (below). A
             // write call that answers GONE still sets each result: OK for
             // the writes of the line requests that went before the
             // failing one, NOT_WRITTEN for the rest (D-351). One that
             // answers FAILED sets each too (0.61; D-411)
    REFUSED  // (0.76; #675) the configuration asks of this unit what its
             // backend cannot serve (a helper thread for outputs, a kernel
             // without the GPIO character device, ...), so no retry can
             // help until the configuration or the unit changes; from
             // open_channel and release_lines only; no line was requested
             // or released. The main thread retries the open at the
             // channel's maximum back-off, as ABSENT, logged once; the stop
             // step never retries it (13.4). A cycle call that answers it
             // is taken as FAILED (cycle_status)
};
// The values are those of `last_status` (11.1): appended only.
static_assert(static_cast<int>(HalStatus::REFUSED) == 5);

// What the framework takes from a cycle call (read_inputs, write_outputs,
// set_safe_state): REFUSED, which only an open may give, is FAILED.
[[nodiscard]] constexpr HalStatus cycle_status(HalStatus status) noexcept;

// One write of an output line: the raw value, after the conversion of 8.4.
struct HalWrite {
    // The output's target point by its index within the channel: the
    // channel's devices in order, then each device's points. Its binding
    // (ProtocolData) names the line, which no other point has (CF-662).
    std::uint32_t point = 0;
    RawValue value{};
};

// The result of one HalWrite, in the same order (13.5: how each maps to an
// order's result and to a fail-safe state).
enum class HalWriteResult : std::uint8_t {
    OK = 1,       // the line holds the value
    REFUSED,      // the backend or the line refused it; the line is as before
    NOT_WRITTEN,  // nothing was written (the channel was not usable)
    UNKNOWN       // the call failed part way; the line's level is not known
};

// Why a channel's calls run where they do (13.1; 0.38), for the record of
// its placement (11.3, `io-channel-placement`).
enum class PlacementReason : std::uint8_t {
    SCAN_EXPLICIT = 1,  // `scan: every_cycle`: the scan thread
    HELPER_EXPLICIT,    // `scan: helper`: a helper
    IIO,                // every `iio` channel: a helper (phase 2)
    AUTO_PLATFORM,      // `scan: auto`, the chip and every ancestor on the
                        // platform bus (memory-mapped): the scan thread
    AUTO_OFF_PLATFORM   // `scan: auto`, an ancestor on another bus: a helper
};

// The bus a channel's device sits on, as its open found it (11.3,
// `io-channel-placement` BUS; 0.68): what the call bound was derived from.
// NONE: no device of a bus (the simulator, a test HAL). For a GPIO chip,
// the first device above it whose bus is not `platform`: I2C, SPI, USB or
// OTHER; PLATFORM when every one is; UNKNOWN when it could not be read.
enum class PlacementBus : std::uint8_t {
    NONE = 1,
    PLATFORM,
    I2C,
    SPI,
    USB,
    OTHER,
    UNKNOWN
};

// Where a channel's calls run, and how long one may take (13.1; 0.38).
struct HalPlacement {
    // True: read_inputs, write_outputs and set_safe_state of the channel
    // run on a helper thread (`scan: helper`, every `iio` channel, an
    // `auto` GPIO chip with an ancestor off the platform bus); false: on
    // the scan thread.
    bool helper = false;
    // The longest one of those calls may take on the channel, derived by
    // the backend from what the open found: for a bus, the messages per
    // call times the bus's own timeout per message times its tries; for
    // SPI, the kernel's own wait for each transfer (about twice the
    // transfer's time at its speed, plus 200 ms), summed over the call's
    // transfers, so that the stall rule never fires before the kernel
    // gives up. Where the open cannot read these (a GPIO expander: an I2C
    // adapter's timeout has no file, and the transfers per call are the
    // chip driver's), the cap: a backend reports a smaller bound only if
    // it never falls below what the kernel can take (0.68). Greater than 0
    // and at most MAX_CALL_BOUND_NS. The stall bound and the join bound of
    // 13.1 are this plus 1 s.
    std::int64_t call_bound_ns = 0;
    // Why: it agrees with `helper` (SCAN_EXPLICIT and AUTO_PLATFORM with
    // false, the others with true).
    PlacementReason reason = PlacementReason::SCAN_EXPLICIT;
    // The bus the open found (0.68), for the record.
    PlacementBus bus = PlacementBus::NONE;
};

// The cap on a call bound (0.38): 5 s. A channel whose derived bound is
// above it fails its open: the framework closes the state and treats the
// open as FAILED, with a reason naming the bound and the cap. So the stop
// budget is fixed (13.4).
inline constexpr std::int64_t MAX_CALL_BOUND_NS = 5'000'000'000;

// Why a channel is opened (0.51; #525, D-351). START: the first open, and
// every open of the stop step; each output is requested by its `at_start`.
// REOPEN: an open after the channel's device went away (GONE), until one
// succeeds; each output with a safe value is requested at it, whatever
// its `at_start`, and every other output as it is (hold).
enum class OpenKind : std::uint8_t { START = 1, REOPEN };

// Whether an open of `kind` requests `output` at its safe value: at START
// its `at_start` is `safe`; at REOPEN it has a safe value. An output the
// backend holds (W1) never is. The one rule for every backend and for the
// framework, which takes the open's safe level as the output's fail-safe
// write.
[[nodiscard]] inline bool opens_at_safe(const CompiledOutput& output,
                                        OpenKind kind) noexcept;

// What a line of a channel's new configuration keeps of the old one
// (0.55; D-404): `kind` SAME, RECONFIGURE (the same physical line and
// electrical meaning, other settings) or REPLACE; `old_point`, the index
// of the old point on the same physical line, or NO_POINT for a new line.
enum class LineChangeKind : std::uint8_t { SAME = 1, RECONFIGURE, REPLACE };
struct LineChange {
    static constexpr std::uint32_t NO_POINT = UINT32_MAX;
    LineChangeKind kind = LineChangeKind::REPLACE;
    std::uint32_t old_point = NO_POINT;
};

// A channel's open lines: the backend's state, a class derived from this.
// Created by open_channel on the main thread and owned by the framework,
// which destroys it after close_channel. The cycle calls no read_inputs,
// write_outputs or set_safe_state for a channel until its open has
// succeeded: the main thread hands the state to the scan thread or the
// channel's helper with one release store that the cycle reads with
// acquire, and takes no lock the cycle takes (13.5), so no two threads
// ever touch it.
class HalChannelState {
public:
    HalChannelState() = default;
    virtual ~HalChannelState() = default;
    HalChannelState(const HalChannelState&) = delete;
    HalChannelState& operator=(const HalChannelState&) = delete;
    HalChannelState(HalChannelState&&) = delete;
    HalChannelState& operator=(HalChannelState&&) = delete;
};

class Hal {
public:
    Hal() = default;
    virtual ~Hal() = default;
    Hal(const Hal&) = delete;
    Hal& operator=(const Hal&) = delete;
    Hal(Hal&&) = delete;
    Hal& operator=(Hal&&) = delete;

    // Main thread, the loader thread, or the check mode (10, 17 B-12).
    // Allocates; never opens a device (CS B.1). Validates every binding of
    // CS annex B and compiles it into `out`, built aside, as
    // FrameProtocol::configure does (2.2): each point's line binding in its
    // ProtocolData, each output's `at_start` in CompiledOutput::fail_safe,
    // and each output's lists as one write of its target line (the order's
    // value, high for `on`, low for `off`; 8.5). Errors go to `errors`
    // (CW-660, CF-662). An allocation failure is RESOURCE_EXHAUSTED, never
    // thrown. The framework then refuses an output left without `at_start`
    // at its place (CF-642).
    [[nodiscard]] virtual Status describe_channels(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept = 0;

    // Main thread (0.75), where a loaded version is first handled: at the
    // start, at a generation change (after G3's read and before D-404's
    // step 0) and at a live reload, before any plan, build, end, pause or
    // hand-over. `running` is the configuration served, null for the
    // process's first; `next` the one loaded. Not OK refuses `next` for a
    // limit of the process: the first version ends the run with EXIT_LIMIT
    // (5); a later one is refused as a reload is, or, at a generation
    // change, cannot be used (G3 below), and the process keeps running.
    // The HAL keeps no copy of either. The default admits every
    // configuration. `scada-io` refuses a version whose descriptors
    // (its estimate, 13.1) exceed RLIMIT_NOFILE.
    [[nodiscard]] virtual Status admit(const CompiledConfig* running,
                                       const CompiledConfig& next) const noexcept;

    // Main thread, outside the cycle. Finds each device by its stable
    // identity (a GPIO chip's label, an IIO device's name), never by its
    // number, so a device plugged back in under another number is found
    // again (13.5). Requests the lines of `channel`, inputs as inputs and
    // each output by `kind` (0.51): at its safe value where opens_at_safe
    // says so; at START, an output whose `at_start` is LEVEL at
    // `start_level` (0.44); else as it is (hold). A REOPEN never uses
    // LEVEL. An output is requested at its level in the line request
    // itself (the level read for hold, the safe value, `start_level`), so
    // the line never takes another level on the way. Allocates. Strong
    // guarantee: on FAILED or ABSENT every line it requested is released,
    // `state` stays empty, and no close_channel follows.
    [[nodiscard]] virtual HalStatus open_channel(
        const CompiledChannel& channel, OpenKind kind,
        std::unique_ptr<HalChannelState>& state) const noexcept = 0;

    // Main thread, outside the cycle, on a state open_channel set: after
    // `set_safe_state` at an orderly stop, and at a reload or detach that
    // ends the channel (13.4). Releases the lines; the framework then
    // destroys `state`.
    virtual void close_channel(const CompiledChannel& channel,
                               HalChannelState& state) const noexcept = 0;

    // Main thread, after open_channel, or reconfigure_channel, answered OK
    // on `state`, before the state is handed over (13.1; 0.38). Makes no
    // system call and allocates nothing: what the answer needs (the chip's
    // bus, the bus's timeout) is found by open_channel, or by
    // release_lines for `next`, and kept in `state`. The answer is the same
    // for the same state until the channel is opened again or handed over;
    // after an OK reconfigure_channel it is `next`'s, whose `scan` or chip
    // may differ (0.68; D-407).
    [[nodiscard]] virtual HalPlacement placement(
        const CompiledChannel& channel,
        const HalChannelState& state) const noexcept = 0;

    // Main thread, as `placement`: after an OK open_channel, or an OK
    // reconfigure_channel, on `state`, before the state is handed over
    // (0.64; D-411). `out[i]`, for the point `i` of `channel`, gets the level
    // that call found on an output line it requested as it was (hold), and
    // keeps it at; NOT_KNOWN for any other point, and where the backend
    // could not read it. The caller sizes `out` to the channel's points.
    // Makes no system call and allocates nothing: what it gives was read by
    // the call and kept in `state`.
    virtual void found_levels(const CompiledChannel& channel,
                              const HalChannelState& state,
                              std::span<LineLevel> out) const noexcept = 0;

    // Loader or main thread (0.55; D-404). What each line of `next` keeps
    // of `old`, the same channel in two configurations: `out` has one
    // entry per point of `next`, sized by the caller; an `out` of another
    // size gets every entry REPLACE with no old point. Run as soon as
    // `next` is loaded, before the old outputs end (13.5's order). Compares the
    // backend's own bindings (the line identity of 13.5's hand-over), so
    // that the framework needs no canonical form of them. Makes no system
    // call and allocates nothing.
    virtual void classify_change(const CompiledChannel& old,
                                 const CompiledChannel& next,
                                 std::span<LineChange> out) const noexcept = 0;

    // Main thread, outside the cycle, after the scan thread and the
    // channel's helper are joined (0.63; D-404): the first half of a
    // hand-over. Makes ready in `state` all that reconfigure_channel needs,
    // `changes` being as classify_change gave them; then releases every line
    // of `state`, opened for `old`, that `next` does not keep in place.
    // Requests and writes no line, and touches none that is SAME or
    // RECONFIGURE (but for inputs that share a line request, below). What is
    // made ready is `state`'s own: no pointer into `old`, `next` or
    // `changes` stays. OK: reconfigure_channel with the same arguments may
    // follow, once; or close_channel. FAILED: no line was released, and only
    // close_channel may follow. REFUSED (0.76; #675): `next` asks of this
    // unit what the backend cannot serve; as FAILED, but no defect: the
    // framework counts no fallback (`io-channel-handover-failed`), closes
    // the state and opens `next` as a REOPEN, which answers REFUSED and is
    // logged once there.
    [[nodiscard]] virtual HalStatus release_lines(
        const CompiledChannel& old, const CompiledChannel& next,
        std::span<const LineChange> changes,
        HalChannelState& state) const noexcept = 0;

    // Main thread, as release_lines: the second half (0.55; D-404), after
    // release_lines answered OK on every channel that is handed over.
    // RECONFIGURE lines are reconfigured in their line request at the level
    // they hold, never released; then the lines released by release_lines
    // or added by `next` are requested, an output by its `at_start`. Without
    // an OK release_lines on this `state` since its open, or a second time
    // after one: FAILED. OK: `state` serves `next` only. FAILED: `state` is
    // valid only for close_channel, which releases every line it still
    // holds, kept or requested here, and the levels of its output lines are
    // not known.
    [[nodiscard]] virtual HalStatus reconfigure_channel(
        const CompiledChannel& old, const CompiledChannel& next,
        std::span<const LineChange> changes,
        HalChannelState& state) const noexcept = 0;
    // Any thread (0.59; the pair since 0.63). Whether a state of `old` can
    // be reconfigured to `next` at all: one backend, which reconfigures,
    // serves both. False: neither release_lines nor reconfigure_channel is
    // made for it, and a hand-over closes it and opens it as a REOPEN
    // (io-channel-reopened, NOTICE).
    [[nodiscard]] virtual bool reconfigures(
        const CompiledChannel& old,
        const CompiledChannel& next) const noexcept = 0;

    // Scan thread, or the channel's helper (13.1). Reads every input point
    // of `channel` once, one sample each, into `out`; a sample's `point`
    // is the point's index within the channel, as HalWrite's. Allocates
    // nothing.
    // Bounded: on the scan thread a memory-mapped controller's call,
    // microseconds (13.3). FAILED: no sample. GONE: no sample, and the
    // state is not usable again (below).
    SCADA_RT [[nodiscard]] virtual HalStatus read_inputs(
        const CompiledChannel& channel, HalChannelState& state,
        SampleSink& out) const noexcept = 0;

    // Scan thread or helper. Writes `writes` (at most one per line, as the
    // framework gives them) in one call where the backend can, and sets
    // `results[i]` for `writes[i]`; `results.size() == writes.size()`.
    // Allocates nothing; bounded as read_inputs. GONE as read_inputs': the
    // framework ends the channel; the results are still set, OK for the
    // writes of the line requests that went before the failing one,
    // NOT_WRITTEN for the rest (D-351). FAILED: the results are set too, as
    // each line has it (D-411); a write whose result the backend does not
    // set is NOT_WRITTEN, which the framework sets before the call.
    SCADA_RT [[nodiscard]] virtual HalStatus write_outputs(
        const CompiledChannel& channel, HalChannelState& state,
        std::span<const HalWrite> writes,
        std::span<HalWriteResult> results) const noexcept = 0;

    // As write_outputs, for the fail-safe writes of 8.13, on the scan
    // thread or helper and in the stop step (13.4). The values are the
    // framework's, from the one fail-safe table: a backend may use a faster
    // or hardware-assisted path, never other values.
    SCADA_RT [[nodiscard]] virtual HalStatus set_safe_state(
        const CompiledChannel& channel, HalChannelState& state,
        std::span<const HalWrite> writes,
        std::span<HalWriteResult> results) const noexcept = 0;
};

}  // namespace scada::driver
```

- **Where the compiled `io` data lives.**
  - A point's line binding (chip, line, direction, `active_low`, `bias`,
    `debounce`, IIO channel, `filter`, `clamp`) is the backend's
    `ProtocolData` on `CompiledPoint`.
  - A `HalWrite` and a sample of `read_inputs` name a point by its index
    within the channel: the channel's devices in order, then each device's
    points. The point's binding names the line, and no two points of a
    channel share a line (CF-662), so no device index is needed. The
    framework maps the index to the device and the point.
  - `at_start` (`hold`, `safe`) is a framework field of
    `CompiledOutput::fail_safe`, compiled by `describe_channels`. The
    framework refuses an output that `describe_channels` left without one,
    at the output's place (CF-642), so no local output has an undefined
    start level.
  - Each output's lists are one write of its target line.
  - `control_attach_grace` (CS, per process) is a `CompiledConfig` field
    from the framework's common compile.
- **The cycle (13.1, 13.3).** Per channel, on one thread, each call bounded
  by 13.3:
  1. `set_safe_state` with the fail-safe writes due;
  2. `write_outputs` with the orders taken. A line with a fail-safe write
     due is left out of that cycle's `write_outputs`. An order accepted in
     the same cycle ends the fail-safe condition first (8.13.2), so that
     only the order is written;
  3. `read_inputs`, each sample through the processing of 5;
  4. STALE (7.5);
  5. after every channel, `clock_nanosleep` to the next period.

  No call allocates, and none makes a system call outside 13.3. A helper
  holds nothing that `set_safe_state` needs. A helper stuck past its call
  bound plus 1 s is treated as failed calls (13.1): its fail-safe writes
  stay PENDING, an order whose write is in flight is answered TIMEOUT
  `NO_RESPONSE` once and never again by the late result, and at a stop
  or a channel end 13.1's bounded wait applies. At a reload's end or a
  stop, the orders waiting behind a helper's exchange are refused ABORTED
  `NOT_STARTED`; those in the exchange are answered by its result, or as
  at a stall when the end's bound passes (0.80; #705, D-420).
- **Results.**
  - An order's write (8.8): OK answers OK; REFUSED answers DEVICE_ERROR
    `DEVICE_FAULT`; NOT_WRITTEN answers REJECTED `COMM_FAIL`; UNKNOWN
    answers TIMEOUT `NO_RESPONSE`, and the output's state is marked unknown
    until a read or a later write settles it.
  - A fail-safe write (8.13.3, 8.13.4): OK moves the output to APPLIED;
    REFUSED and UNKNOWN count toward `failsafe_max_refusals`; UNKNOWN is
    never APPLIED, it stays PENDING and is repeated; NOT_WRITTEN stays
    PENDING and is repeated.
  - A write call that answers FAILED (0.61; D-411): each write keeps the
    result that the backend set for its line, and the two rules above apply
    to each. So an order whose line took its value is answered OK, though
    another line of the call failed. A write whose result the backend did
    not set is NOT_WRITTEN. The call is still a failed call: its devices
    are DEMOTED (below). Before 0.61 every write of a FAILED call was taken
    as NOT_WRITTEN.
- **A disabled device of an enabled channel** (3.5; D-334). `open_channel`
  is given the whole channel, so the backend leaves out the lines of a
  device with `enabled: false`: they are not looked for and not requested,
  get no `at_start` level, give no sample to `read_inputs`, and are not
  written; a write that names one is REFUSED. A disabled channel is never
  opened (3.5, 12).
- **A failed call on an open channel** (0.36; D-344). Its devices are
  DEMOTED (3.5) and its inputs BAD with COMM_FAIL; check 8 refuses requests
  to them (13.2). After 10 OK `read_inputs` calls in a row the devices are
  RUNNING again. The main thread logs `io-device-demoted` and
  `io-device-recovered` (11.3), each limited per device to one at once and
  one summary per 10 s, so a channel that fails on and off cannot flood the
  log.
- **Fail-safe writes and orders of a DEMOTED device are not alike**
  (0.36; the committee's ruling of 2026-12-23 on #518). A due fail-safe
  write stays PENDING only while the HAL calls fail: it goes out on its
  normal path in the cycle after the first OK call, the first that begins
  with the channel usable (D-253), without waiting for the 10 OK calls that
  end DEMOTED, with no extra system call and no allocation. Only an OK
  write makes it APPLIED; a REFUSED or UNKNOWN result stays PENDING with
  8.13's back-off, counts toward `failsafe_max_refusals`, and is journalled.
  Requests and orders stay refused (DEVICE_UNAVAILABLE) until the device is
  RUNNING.
- **A channel `open_channel` could not open.**
  - Each output of it is not driven, and its level is not known: it is the
    kernel's or the hardware's default; CS annex B is to name it per
    binding (#107).
  - Its tags are BAD: COMM_FAIL for FAILED; for ABSENT, 5.2's ABSENT,
    without COMM_FAIL.
  - Commands to it reach the scan thread and are refused there as check 11
    refuses a remote order whose connection is down: REJECTED `COMM_FAIL`,
    nothing sent (D-254). Check 8 does not apply: its devices are
    `CONNECTING`, which check 8's list (8.2) does not name.
  - Its fail-safe writes stay PENDING and are journalled as not applied,
    and an alarm stands, so an operator can see that `at_start` never
    happened.
  - The main thread retries it outside the cycle: FAILED at the channel's
    back-off; ABSENT at the channel's maximum back-off, so that a device
    unplugged and plugged back in (an I2C or USB expander) is found again
    without a restart. ABSENT is logged once per change between absent and
    present, not at every retry. On success `at_start` applies, then any
    fail-safe write still due.
  - The cycle calls no `read_inputs`, `write_outputs` or `set_safe_state`
    for a channel until its open has succeeded; the main thread hands the
    state over with one release store that the cycle reads with acquire,
    and takes no lock the cycle takes.
  - `open_channel` finds a device by a stable identity (a GPIO chip's
    label, an IIO device's name), not by its number, so a device plugged
    back in under another number is found again.
- **The `iio` backend (0.57; #107 107-h1, D-403).** Analog inputs only,
  single values, read from the IIO bus of the system file system
  (`/sys/bus/iio/devices`); buffered capture and outputs are reserved (13.1).
  - `open_channel` finds the device by its `name` attribute and opens each
    point's `<channel>_raw` attribute, read-only, one descriptor per point
    held until `close_channel`; a disabled device's points are not opened
    (3.5). Any kind opens the same way: the channel has no output.
  - It is ABSENT when the kernel has no IIO bus, no device has the name, a
    point's channel is not on the device (neither `_raw` nor `_input`), or
    an open answers ENOENT or ENODEV (the device went away).
  - It is FAILED when two devices have the name; when a device's name
    could not be read and none matched (it might be the one); for a channel
    with only `_input`, "channel {c} has no `_raw` (only `_input`); not
    supported"; for a channel name that is not an attribute name (only
    letters, digits, `_` and `-`, at most 64 bytes with the suffix, so a
    differential channel such as `in_voltage1-voltage2` is one); and for
    EACCES and every other error. Each failed open is logged as
    `io-iio-channel-not-opened` (11.3).
  - `placement`: a helper, reason `IIO`, call bound 1 s, fixed, with no
    key. A site whose converter is slower needs a per-channel key, which
    the configuration schemas contract rules when one appears.
  - `read_inputs`: one `pread` at offset 0 per point, on the descriptors of
    the open (13.3), which makes the driver take a new value; a read that
    answers EINTR is made once more. ENODEV is GONE (on a helper, a failed
    call until 107-f2); any other error is FAILED; both give no sample.
    Otherwise there is one sample per point: VALUE with the converter's
    integer as a FLOAT sample of 64 bits, or DEVICE_INVALID for a text
    that is not an optional `-`, 1 to 16 decimal digits of at most 2^53 in
    magnitude, and an optional newline. `scale` (CS 4.7) makes the value.
    `filter` and `clamp` are not applied by the backend: the framework
    clamps, then filters, the scaled value (5.1 step 4; 0.66, D-412), and
    validation refuses them until `io` sets that rule (configuration
    schemas CF-670, D-405, withdrawn in 107-h3 part 2).
  - `write_outputs` and `set_safe_state`: FAILED; an `iio` channel has no
    output (CS B.1).
- **A channel whose device is gone (0.37, 0.42; #525, D-346, D-351).** A
  device can go away after the open (an I2C or USB expander unplugged):
  its line requests stay, and every call on them fails with ENODEV. The
  backend then answers GONE, from `read_inputs`, `write_outputs` or
  `set_safe_state` (the last two from 0.42).
  - Any channel is ended, with or without outputs (0.42; in 0.37 GONE on
    a channel with outputs was a FAILED call), a channel served by a helper
    too (0.60; D-406; until then a helper's GONE was a FAILED call). The
    call that answers GONE is the channel's last: no other call is made on
    its state in that cycle, or in the helper's request. A write call that answers GONE still sets each result, per
    line request: OK for the writes of the requests that went before the
    failing one, which keep their results and their orders' answers;
    NOT_WRITTEN for the failing request and those after it.
  - The scan calls the backend no more for that channel. Its points read
    5.2's ABSENT (BAD, no COMM_FAIL), counted in `points_absent`, its
    outputs' targets included: a write of the call that answered GONE is
    not shown over it, and they stay ABSENT while it is gone; its
    devices are CONNECTING (3.5), each with a new epoch, so an order
    checked before is refused at its execution; the channel's `state` is
    0 (11.1).
  - Requests to it are refused as for a channel not open: REJECTED
    COMM_FAIL at check 11, nothing sent. A `READ_NOW` held when it goes is
    answered TIMEOUT `NO_RESPONSE` (8.14). An order of the cycle that is
    not written, in the `write_outputs` that answered GONE or after a
    `set_safe_state` that did, is answered REJECTED COMM_FAIL, nothing
    sent, by a device already CONNECTING. No order is written again after
    the reopen: a requester asks again. A live selection on its outputs
    ends (8.6), since its device's epoch moved (D-184), so its OPERATE is
    refused `NOT_SELECTED`. A refresh (8.12, from phase 5) ends, since its
    device is no longer usable.
  - Its outputs (the committee's rule 1 on #525; D-351): the level an
    applied fail-safe write set is no longer known, so each APPLIED row
    goes back to PENDING (8.13.3), journalled as `level_unknown`, and
    `<output>.failsafe` shows 2 in the same cycle. Nothing is sent while
    the channel is gone; the write goes at once in the cycle that takes
    the reopened state over (8.13.4). A row PENDING stays PENDING, FAILED
    stays FAILED, NONE claims nothing, and a row whose channel is being
    ended had its one write answered and is left as it is. An orderly
    stop does not wait for a gone channel: its rows still PENDING are
    journalled NOT_APPLIED and left to the stop step; a reload end finds
    no state to write and leaves them PENDING, NOT_APPLIED, not FAILED.
  - The scan hands the state back to the main thread with one release
    store, after its last use of it; the main thread reads it with
    acquire and takes no lock the cycle takes.
  - On a channel served by a helper (0.60; D-406): the helper makes no
    further call in that request, lets the state go (one release store)
    and then publishes its answer; a write call it did not make reads as
    NOT_WRITTEN. The scan, which takes the answer with acquire, ends the
    channel as above and hands the state back; the helper is handed the
    reopened state as any. A GONE in a late answer, after a stall (13.1),
    ends the channel when the answer is taken. A helper given up on
    (13.1) does neither: its state is never closed.
  - A GONE the scan never took (0.60; D-406): when the scan is joined
    before it takes a helper's answer (a generation change), the main
    thread takes that answer after the scan and the helpers are joined
    and before any line is held. A channel whose answer holds a GONE is
    held as gone. So is a channel ended as gone and not yet taken back at
    a generation change, on the scan thread or a helper: it is held gone
    and opened as a REOPEN. A channel held gone gets no call but its
    close, and is opened under the next configuration as a REOPEN, as one
    gone while held, never at LEVEL, and taken over as one. The main thread then calls
    `close_channel`, with no `set_safe_state` (its device cannot be
    written), and retries `open_channel` as for
    ABSENT, at the channel's maximum back-off. A retry that answers ABSENT
    is no change to log; one that answers FAILED is, and is retried at
    the channel's back-off.
  - The reopen is an open: its state is handed over and taken over as
    any. Each input point's state starts again, as at an attach (9.1):
    filters and STALE timers; a debounce in the decode (D-350) is the
    backend's and starts again with the new state. Its input points stay
    as the end left them, ABSENT, until the reopened channel's first
    `read_inputs`, which writes them as any read does. `connects` counts
    the reopen.
  - Its outputs at the reopen (0.51; the committee's rule 2 and its
    answers on #525, D-351). Every try after a GONE, until one succeeds,
    is an open of kind REOPEN: the device that came back may be a new or
    a reset one. Each output with a safe value is requested at it in the
    line request itself, whatever its `at_start`; every other output is
    requested as it is (hold).
    - The open at the safe value is the output's fail-safe write: in the
      cycle that takes the state over, a FAILED row starts again as
      PENDING, its refusals reset and journalled (only at a reopen that
      succeeded); then a PENDING row whose action is that safe value is
      APPLIED and is not sent again at the device's return. A row whose
      action is another value (`release`) is sent at the return, as any
      PENDING row. Whatever its row's state, the output is journalled
      `reopen` once ("level set by the reopen", 11.3; 0.56): the open
      moved the line, and in normal control nothing else says so. Its
      target shows the safe value as an OK write's would (UNCERTAIN,
      LOCAL_TIME).
    - An output requested as it is: after a device reset its level is
      likely the chip's power-on default, not what was last written, so no
      old level is shown. Its target shows the level that the open found
      (0.64, "The level found" below), or, where the backend could not read
      it, BAD with NOT_INIT, as before any write, until its next OK write. Each such reopen is
      logged once (`io-output-level-uncertain`, 11.3). No earlier order is
      written again: a requester asks again.
    - At a generation change (D-355): a channel whose device answered GONE
      while its lines were held, or before they were held (0.60; D-406), is
      opened as a REOPEN, its outputs
      requested as a reopen requests them (the safe value, else as found),
      never at LEVEL; and a channel with an output at LEVEL whose open
      fails (ABSENT or FAILED) is retried as a REOPEN, since its device may
      have gone and come back meanwhile.
    - The take-over follows the open's kind as the main thread handed it
      over, never the scan's own record of a GONE: every open that was a
      REOPEN, on either path above or after a GONE, is taken over as a
      reopen (the `reopen` record for a safe output, and APPLIED if its
      row was PENDING at that value; the level found, or NOT_INIT, and
      `io-output-level-uncertain` for one with no safe value).
  - The end and the return are logged (11.3, `io-channel-open` STATE
    `gone`, then STATE `open` WAS `gone`), limited per channel as
    `io-device-demoted`.
- **The level found** (0.64; the committee's Q2 on 107-g3, D-411). An open
  that requests an output as it is, at START or REOPEN, reads the line's
  level and holds it there (13.4). `found_levels` gives it, and the take-over
  shows it as the output's target: UNCERTAIN with LOCAL_TIME, as after an OK
  write, never GOOD. It is not a level that this process wrote: no record of
  a write, no change of a fail-safe row, and nothing to open at LEVEL later.
  An output that the open gave a level (`at_start: safe`, a safe value at a
  REOPEN, LEVEL) has none found. After a hand-over the same holds for an
  output that is new; one that was kept shows what it showed.
- **A generation change with local outputs** (0.44; the committee's ruling
  on 107-c2b-3). **Review by a person.**
  - At G3 the loader thread reads the new version's expanded file, with
    `read()` and the checks of a start, and shares no lock with the scan. An
    output the new version does not serve ends as above. An output whose
    line may have changed counts as not served.
  - The wait for the file is bounded. If the file is not read in that time or
    cannot be used, every output takes its `on_shutdown`. A file that the
    HAL does not admit (`Hal::admit`, 0.75; `scada-io`'s descriptors) cannot
    be used: every output takes its `on_shutdown` (a `hold` output is not
    written and is named no longer controlled), the process stays up,
    refuses the version (`driver-config-refused`, its REASON naming the
    HAL's) and waits for the next one; the running record keeps the version
    last served.
  - The scan thread and the helpers are then joined. The main thread alone
    holds the lines of the outputs that stay, open, until the new
    configuration is ready. If the limit of G6 passes first, it writes their
    safe values with `set_safe_state` itself, once, journalled and logged as
    any fail-safe action. A helper given up on (13.1) means no hand-over:
    the process ends as a stall.
  - Then the lines are handed over (0.55; D-404), as below. No line that
    the hand-over keeps is released or requested again, and none is
    written.
- **The hand-over of a channel's lines** (0.55; the committee's rulings on
  #107 107-d2, D-404), at a generation change and at every reload of
  `scada-io` (12). **Review by a person.**
  - `classify_change` gives, for each line of the new channel, what it
    keeps of the old one: SAME, RECONFIGURE or REPLACE, and the index of the
    old point on the same physical line, or none (a new line). The backend
    compares its own bindings: the chip or device, the line, its direction,
    `active_low`, `bias` where the line is an output or a feedback input
    (0.58), and any drive-mode key (push-pull, open-drain, open-source) if
    one is added. A change of any of these, or of what the electrical level
    means, is REPLACE, never RECONFIGURE.
    A point renamed or moved within the channel is matched by its line, so
    it is SAME or RECONFIGURE. The correspondence carries each output's
    level last written and each point's per-point state (an input's
    debounce, an output's fail-safe row at a reload) to the new point.
  - An output whose line has no correspondence, or is REPLACE, is a new
    output: the old line writes its old `on_shutdown` once and is
    released, and the new line is requested by its `at_start`, both
    journalled: the end as any end, and the new line, where its `at_start`
    set it to its safe value, by one `replaced` record at the take-over
    (11.3; 0.59); `hold` sets nothing and records nothing. An old point
    with no new line ends as an output that is no longer served (8.13.1).
  - **Release, then request** (0.63; D-404). After the joins the lines are
    handed over in two steps over all the channels, so that a line that
    moves between two of them is free when its new channel requests it:
    1. Each channel that is handed over: `release_lines`, which makes ready
       all that the second step needs and then releases the lines that the
       new channel does not keep in place. A channel that is not handed over
       is closed in this step: one with no channel in the new
       configuration, one whose device went away while it was held or just
       before (0.60; a state given back by then was closed already), one
       whose backend does not reconfigure, and one whose `release_lines`
       answered FAILED, which takes the fallback.
    2. Each channel whose `release_lines` answered OK:
       `reconfigure_channel`. SAME lines are untouched; RECONFIGURE lines
       are reconfigured in the line request, at the level they hold, never
       released (logged `io-output-reconfigured` for an output, 11.3); the
       REPLACE and new lines are requested. On OK the state serves the new
       channel only. On FAILED it is good only for `close_channel`, and the
       levels of its output lines are not known.
    `close_channel` after either step releases every line the state holds,
    exactly once. A line that moves between two channels is a new output of
    the second: its old output writes its `on_shutdown`, the new one takes
    its `at_start`.
  - The handed state is the channel's open: no `open_channel` follows. It
    is handed to the new scan as an open is, and taken over as HANDED:
    each output's target keeps its value, quality and flags exactly as
    they were (0.59); nothing is written or journalled. After an OK write
    that is UNCERTAIN with LOCAL_TIME (8.10), after a write of unknown
    result BAD with COMM_FAIL, and NOT_INIT if it was never written: a
    hand-over adds no doubt and takes none away. `placement` is asked again
    on the handed state.
  - **A backend that does not reconfigure** (`reconfigures` false for the
    old and the new version of the channel, its backend changed under the
    same name included; 0.59): no `reconfigure_channel` is made; the channel is closed, once, and
    opened as a REOPEN, as the fallback is, but logged
    `io-channel-reopened` (NOTICE) and not counted: the expected path of
    another backend, or of one whose reconfiguration is not written yet
    (`iio`), not a defect.
  - **The fallback**, only when `reconfigure_channel` answers FAILED: the
    channel is closed, once, and opened as a REOPEN (every output with a
    safe value at it, every other as found, never LEVEL), counted and
    logged `io-channel-handover-failed` (WARNING, with its reason). A
    fallback is a defect of the backend or the unit, not an expected path.
    The rules of a crash hold between that close and open (13.4).
  - A channel whose device answered GONE while its lines were held is not
    handed over: it is closed and opened as a REOPEN, as before.
  - **The order** (D-354): `classify_change` as soon as the new
    configuration is loaded; then the ended outputs' `on_shutdown`, under
    the running record of the old version: those no longer served, those
    whose line is REPLACE, and the old outputs no new line corresponds to;
    the joins; the running record of the new version; then the two steps
    above, which only release and request again the lines not kept, whose
    old outputs have already ended. So up to the new
    record every old line not kept has had its `on_shutdown` written, and
    no crash leaves one undriven by the stop step (13.4). If the record
    cannot be written, nothing of the new version takes effect and the
    lines stay held.
  - **Line requests.** A backend requests each output line in a line
    request of its own, so that an output's line is reconfigured or
    replaced without touching another's. Inputs may share a request. At a
    hand-over (0.65; D-411), a request whose input lines are all SAME is
    kept; one with any changed, new or gone input is released and requested
    again whole; its kernel debounce starts again; outputs are never in
    such a request.
  - **Glitch-free.** A backend is free of glitches at a hand-over only if
    it keeps a SAME line's request, reconfigures a RECONFIGURE line's
    request in place, and requests each output line alone. The `gpio`
    backend meets this (0.65).
- **Stop, reload and crash (13.4).**
  - An orderly stop, and a reload or detach that ends a channel, run
    `set_safe_state` with the outputs' `on_shutdown` values, then
    `close_channel`; `hold` writes nothing.
  - An end while the process goes on writes once (0.44): the journal
    follows the write, and the lines are released after both, whatever the
    write answered. A write not answered OK is `io-failsafe-end-failed`.
  - A reload of `scada-io` is applied live by the hand-over (0.55): only
    an output that is gone or REPLACE moves, by its `on_shutdown` and then,
    if served, its `at_start`. Before 0.55 a reload that was not of an
    identical file sent every output to its end state and opened it again.
  - The stop step `scada-io-safe` uses the same backend calls within its
    5 s bound: `open_channel` with each output it writes as `hold`, and
    every other NOT_REQUESTED (0.64; D-411), so that the line of an
    `on_shutdown: hold` is not touched; `set_safe_state` with the values of
    the same fail-safe table, from the expanded file of 13.4;
    `close_channel`. An open that answers ABSENT is final and no
    failure: no device of the channel is on the unit, so no line of it is
    left to drive (0.42; D-351). One that answers REFUSED is final and a
    failure (0.76; #675). One that answers FAILED is tried again within
    the bound (13.4).
  - `close_channel` comes only after `set_safe_state`, but for the kept
    outputs of a generation change (below). The kernel leaves a
    released GPIO line's level undefined, and a crash releases every line
    at once, before any stop step runs. Crash safety therefore rests on the
    hardware (13.4). After a crash with no stop step, a line is as the
    kernel's release and that hardware leave it, and 13.5 promises nothing
    more.

## 14. Simulator requirements

Every driver ships with a simulator of its protocol (`CLAUDE.md`). A
simulator is a separate process that serves simulated devices over the real
transport (a TCP port, a pseudo-terminal pair) and is controlled by the test
through a control socket, never by the driver under test.

Every simulator must be able to:

1. Serve at least 300 devices across its instances, on one or many
   connections, each with a configured map and values that follow a pattern
   or are set by the test.
2. Answer late, not answer, answer with each of the protocol's error
   answers, send a broken frame, a bad CRC, an answer with another
   transaction id or from another unit, more bytes than the largest legal
   frame; close the connection; refuse a connection; open a connection and
   then answer nothing; stay silent after a power-up.
3. Stop reading (not close) for a set time, then resume (7.3, test 24).
4. Enforce pacing: a minimum interval between requests, a limit of values
   per request.
5. Close an idle connection after a set time; limit its connections.
6. Serve gaps as "illegal address", as zeros or as typed sentinels; refuse a
   read that splits a value; refuse a write of the wrong quantity.
7. Treat ranges as side-effect reads (clear on read, per client), and points
   as write-only.
8. For writes: apply; ignore; clamp; refuse with a chosen error; answer
   busy; leave unanswered; apply part of a list; apply after a delay visible
   in a read-back elsewhere. Count writes per point.
9. A second master acting on the same device.
10. Change its identity; signal a restart.
11. Report every request received, in order, with its time.

Phase 2: the Modbus TCP and RTU simulators (#105, #106) provide 1 to 11
with the Modbus specifics of annex A (exception codes, unit-id routing
with a gateway's offline and cached states, function refusal per device).
A pseudo-terminal has no bit rate, parity errors or RS-485 mode: the RTU
simulator checks framing and the gaps between requests it can measure, and
serial timing is tested on the target board (#41). The `scada-io` simulator
backend (#107) provides 1, 2 (silence) and 8 (apply, ignore) for its HAL
calls, and reports outputs and safe states.

**The `scada-io` simulator** (0.29; D-307). A HAL backend has no wire to
serve over, so the simulator's devices are lines in a shared state that a
separate control tool, `scada-io-sim`, creates and the test drives; the
driver under test only calls the backend:

- **The state.** A file the control tool creates, of a fixed layout
  (section 9 of the coding standard): a header (magic, layout version,
  size, the owner's uid, the counts of channels, lines and report slots),
  then one slot per line and one report ring per channel. `scada-io`, the
  stop step `scada-io-safe` and the tool map it, so that a line keeps its
  level across a crash of `scada-io` and the stop step writes the same
  lines.
- **Finding and checking it.** The environment variable
  `SCADA_IO_SIM_STATE` names the file. It is read only for channels of
  `backend: simulator` and only at `open_channel`, off the scan thread.
  The file is opened without following a link (`O_NOFOLLOW`), and
  `fstat` must show a regular file whose owner is the uid the header
  records, that others may not write, and whose size is the header's
  exact size; the header's magic, version and counts must match, and every
  index is checked against the counts. Otherwise the channel's open is
  FAILED, with its record. `scada-io`, `scada-io-safe` and the tool may run
  as different users: they share the file through its group, and the
  owner is the one the tool recorded. No configuration key names the
  file. Without the variable the lines are kept in the process's own
  memory: the profiles (CS B.3) and the tags work, nothing is reported,
  and the stop step has nothing to write. The installed unit and its
  drop-ins never set the variable.
- **In the cycle.** `read_inputs`, `write_outputs` and `set_safe_state`
  are loads and stores of atomics in the mapping, and the profiles are
  computed from the time: no system call beyond 13.3's `clock_gettime`,
  so conformance test 29 traces the simulator as it traces the test HAL.
  Every position read from the shared file (a ring's head, an index) is
  checked against the header's counts again at each use, not only at
  open, since another process can write it.
- **The control tool** sets an input's value (it replaces the profile
  until cleared, CS B.3); makes a channel's next opens answer FAILED or
  ABSENT, or every call FAILED (2, silence); makes a call take a set time
  (for the slow-call rule of 13.1); makes writes of a line apply or be
  ignored, answered REFUSED (8: apply, ignore); and reads the report.
- **The report.** Each line's level, where a line never written since the
  state was created reads as unset, so that a test can show that nothing
  drove it; and every `write_outputs` and `set_safe_state` write, in
  order, with the line, the value, which call made it and its
  CLOCK_MONOTONIC time, in one ring of fixed size per channel with a
  count of the writes it dropped when full.
  - **One writer per ring at a time.** A channel's ring is written only
    by the thread that serves the channel: the scan thread, or its helper
    (13.1). When a channel moves to a helper, the scan thread stops
    writing at a cycle boundary and publishes the ring's position with a
    release store; the helper reads it with acquire before its first
    write. The tool only reads.
  - **The stop step writes after `scada-io` is gone.** `scada-io` holds
    an open file description lock (`F_OFD_SETLK`, write) on the state
    file from its first `open_channel` until it exits; the kernel drops it
    when the process dies. `scada-io-safe` takes the same lock without
    waiting before it writes: if the lock is held, `scada-io` still runs,
    and the step writes nothing to the simulator, with a record. (Under
    the service manager it runs as `ExecStopPost=`, after the main
    process has gone.)
  - **A torn slot is visible.** Each report slot ends with a sequence
    number, stored last with release: the slot's index in the ring's
    count of writes. A reader takes a slot only when its sequence number
    is the one it expects, read with acquire before and after the slot's
    fields; a writer killed part way leaves a slot the reader reports as
    incomplete.
- **Size.** At least 300 devices across channels (1), one slot per line.


## 15. Conformance tests

Protocol-independent. `libscada-driver` passes them with a test protocol (a
scripted frame protocol over a loopback transport, #104); each phase 2
driver passes them against its simulator (#105 to #107), with the tests of
its own issue. On x86-64 and ARM64. Tests wait on conditions with timeouts,
never on sleeps; timing tests assert order and lower bounds, never upper
bounds on loaded runners (except the timed reload, test 31, with its 2 s).

Interface, threads, real-time

1. Every call runs on its thread (a debug check in the test protocol).
2. A worker that stops moving its counter ends the process with its exit
   status within its stall limit plus 1 s (2.6); a worker idle for 60 s and
   a worker in a connect of `connect_timeout` do not.
3. Allocation test of 2.5 on the `scada-io` scan thread and on a test
   protocol worker: 0 allocations per thread (malloc and `operator new`) in
   10,000 cycles with their error paths. Not under sanitizers; native
   runners only.

Samples

4. Each outcome of 5.2 gives its quality and flags; only `COMM_FAIL` counts
   toward demotion.
5. Golden vectors (5.1, 8.4): raw bytes and a binding give value bits,
   quality and flags, bit-identical on both architectures: markers on the
   pattern after word order (one vector with `word_order: little`),
   non-finite without marker, exponent (negative, invalid), scale (integer,
   overflow, decimal), `raw_range`, `on_invalid` actions, enumerations
   (unknown code), double points (codes 0 to 3, a `states` map), counters
   (wrap, saturate, each `on_decrease`), and the write conversions.
6. Several samples of one point in one delivery give that many change
   entries, in order.
7. Time: LOCAL_TIME and the receive time without a device time; a device
   time converted from a local zone, in the repeated and the skipped hour
   (TIME_UNCERTAIN); `trust: unknown` gives TIME_UNCERTAIN; a device time
   older than the last one is written as received.
8. A dependent point with a failed companion is BAD; a plan never separates
   them.

Scheduling

9. Orders before due polls; groups by priority, then by due time.
10. Block merging: N adjacent points send the planned number of requests;
    `no_read`, `atomic`, `exclusive` and `side_effect` ranges are honoured.
11. A merged request refused as an illegal address uses its split form once.
12. Pacing: no two requests to a device closer than its interval; write
    spacing kept with writes first; with N dead devices on a channel a live
    device keeps its period (probe budget, 7.4).
13. Keep-alive: an idle device gets a request outside every side-effect
    range.
14. Clear-on-read: a `side_effect` range is read once per poll; never
    retried, never read by keep-alive, probe, identity or `READ_NOW`; a lost
    answer is not followed by a second read. On `tcp` and `rtu_over_tcp`
    its time-out closes the connection, the other units behind a gateway
    keeping their values and state; on `rtu` nothing closes. A time-out, a
    broken answer, a gateway's `TARGET_SILENT` and a close after the
    request was sent whole are each logged once as
    `driver-side-effect-lost` on every framing; a gateway's `UNREACHABLE`
    and a close before the request was sent whole are not. A broken answer
    closes only `tcp`, as any broken frame does (7.3; 0.33, 0.78).

Failure handling

15. Demotion after `demote_after` failed requests (retries included in one),
    probing at `backoff`, recovery; timeouts within `startup_grace` do
    not count; devices sharing a unit id share the count.
16. A lost connection sets every device of the channel BAD with COMM_FAIL
    at once; a refused connection is `CONNECTING` with COMM_FAIL; the
    back-off resets after the first valid answer, not after connect.
17. STALE after `max_age`, cleared by the next good read, checked at every
    boundary.
18. Identity mismatch with `refuse`: `MISMATCH`, tags BAD without COMM_FAIL,
    writes `CONFIG_MISMATCH`.
19. A gateway that cannot reach a unit demotes that unit only; a busy answer
    and a sentinel-only answer do not demote; cached values with a health
    rule give COMM_FAIL.
20. Device restart from a configured indication: `INITIALISING`, a new
    identity check, selections end.

Write requests

21. Each check of 8.2 has a test that fails a request with its status and
    reason, and the device sees nothing. Source against mode includes the
    O-2 case and every fail-closed case.
22. Selections: every rule of 8.6, including a mode change ending a
    selection and a DIRECT refused on a selected output.
23. Expiry: a request expiring in the worker's queue is EXPIRED and nothing
    is sent; a list interrupted by expiry is `PARTIAL`.
24. **A write that times out** (7.3): the connection is closed abortively
    before the result is posted; the result is TIMEOUT `NO_RESPONSE`
    (executed or not is unknown); the connection is reopened; the write is
    not sent again. Bytes the device's stack has already acknowledged can
    still be executed late, as 7.3 states.
25. No retry: a write is sent once whatever its outcome; a connection lost
    during a write gives `NO_RESPONSE`, and nothing is sent again after the
    reconnect; a write refused before any byte left is `COMM_FAIL`.
26. A whole-word command: the request log shows no read of the register
    before the write, and one write.
27. Rate limits refuse the request over the limit from every source and
    count at the first byte sent.
28. A request taken by a driver killed before it answers is never executed
    twice (TD conformance test 17, with a driver).

Generation change, reload, traces

29. **System-call trace** of 2.5 on the `scada-io` scan thread: only the
    calls of 13.3 over polls, writes, a HAL error and a generation change.
    Once with the simulator backend, and once per hardware backend against
    the kernel's mock devices where #107 can load them. The times are taken
    from clock reads around the HAL calls, not from the tracer, which
    distorts them; they are reported as indicative. Not under sanitizers;
    native runners only.
30. A generation change with a request queued, one taken and not started,
    one in flight: ABORTED by the library, ABORTED `NOT_STARTED`, executed
    once and answered before detach; none acted on after detach; no answer
    in the new generation; an old selection cannot be operated. After every
    attach every tag is written BAD with NOT_INIT before the first request,
    except restored ones.
31. Reload: each row of section 12 applies as stated, within 2 s; a refused
    reload leaves the old configuration running.

Configuration and fuzzing

32. `configure` refuses each error of its binding with its CS code, file and
    line (the driver half of "invalid configuration is rejected with file
    and line", reference 18.2).
33. Fuzz targets, run in the `fuzz` job: each protocol's `frame_state` and
    `decode` (Modbus TCP, Modbus RTU), each protocol's `configure` over
    generated bindings, and the loader of the expanded configuration file
    (CS 13).

Diagnostics

34. Every tag of section 11 exists with its type; counters, `last_ok_time`
    and averages publish at most once every 10 s, states, `last_status` and
    `points_absent` as they change (0.79).

Lost connections and fail-safe

35. **One dead unit behind a gateway of N**, N = 5 and N = 20 on one TCP
    channel: with one unit silent, the others stay GOOD and keep their
    periods, with no reconnect; the dead unit is demoted by its own count
    (7.3). A silent gateway: the connection is closed once the run covers
    every live unit. A gateway that answers "no route" for one unit demotes
    that unit and never closes the connection.
36. A connection the driver closes after a write timeout is reopened; the
    other devices of the channel keep their values, states and identity,
    and are not COMM_FAIL when the reconnect succeeds within one request
    deadline.
37. **The fail-safe state machine of 8.13, row by row,** with `scada-io`
    and its simulator backend in phase 2 (the remote half, with the test
    protocol and Modbus, is added in phase 5, when fail-safe writes of
    protocol drivers are built), reading `<output>.failsafe` at each step:
    - control lost (8.13.2): `scada-control` killed while the output is in
      AUTO gives PENDING, then APPLIED after `after`; with `scada-cmd`
      killed as well (mode OWNER_DOWN, stored AUTO) the same; in MANUAL,
      nothing;
    - grace: `scada-io` attached before `scada-control` at boot and in a new
      generation does not act before `scada-control` is seen up or
      `control_attach_grace` passes; with `scada-control` never starting it
      acts once the grace has passed. A `scada-control` never read up whose
      AUTO request was written: the output takes its action once the
      superseding's hold has passed, not after the grace;
    - superseding: a change to MANUAL, and an accepted request, end the
      condition, cancel a pending write at once, and `<output>.failsafe`
      returns to 0; the later command is not undone;
    - repeats (with the HAL refusing writes): repeated after
      `failsafe_retry` with `<output>.failsafe` 2, then FAILED after
      `failsafe_max_refusals` with `<output>.failsafe` 3;
    - restart of `scada-io` with control still lost: the condition is
      evaluated afresh after the grace and the action taken once;
    - every row with the audit consumer down.
38. **Local outputs at stop, crash and start** (13.4), with the simulator
    backend reporting line levels: an orderly stop gives `on_shutdown`; a
    kill of `scada-io` followed by the stop step gives the values of
    outputs whose `on_shutdown` is `safe` or `release`, and leaves the
    others; `at_start: hold` keeps level and direction, `safe` requests the
    safe state.
39. `READ_NOW` on a demoted device recovers it at once when it answers; a
    second within 10 s is refused `BUSY`; a point in a `side_effect` range
    is refused.
40. `on_invalid: keep_last`: a marker keeps the last value UNCERTAIN with
    STALE, and after `max_age` since the last valid value the tag is BAD.
41. **An order queued across a reconnect** (7.3): a write to one device times
    out with an order for another device queued; the connection closes and
    reopens; the queued order is executed exactly once after the reconnect,
    or answered `COMM_FAIL` with nothing sent when the reconnect fails
    within its expiry.
42. **`rtu_over_tcp` framing:** an answer with another unit id is dropped
    and counts against no unit; a late answer of an abandoned write (its
    address echo differs) is not taken for the next write's; a read timeout
    does not close the connection.
43. **A command before the identity check:** after a probe recovers a
    device, a command that arrives before its identity check has passed is
    refused `DEVICE_UNAVAILABLE` (check 8).
44. **Refresh of a setpoint, row by row of 8.12** (phase 5, with the test
    protocol and Modbus): after a request executed OK the value is written
    again every period and `<output>.refresh` reads 1; a new request
    refused by a check (out of limits) and one refused by the device (an
    exception answer) leave the old value refreshing and `<output>.refresh`
    3; a new request executed OK replaces the value and gives 1; a new
    request that times out ends the refresh with 2 and neither value is
    written again; a restart of `scada-cmd` ends it with 2.
45. **Defaults of remote switching outputs** (8.13.1; phase 5): a `single`
    output of the test protocol with `safe_state: off` and no fail-safe keys
    is written `off` 30 s after `scada-control` is killed in AUTO (not
    before), and is not written at an orderly stop of the driver; one with
    `safe_state: hold`, and a `setpoint`, are not written in either case.
46. **A gateway's answer to a write** (8.8, R-19): the test protocol's
    `TARGET_SILENT` to a write is TIMEOUT `NO_RESPONSE`, the write sent
    exactly once, not retried, and the connection kept; its `UNREACHABLE`
    is REJECTED `COMM_FAIL`, sent once.

Tests of room parts are added with the phase that implements them.

**The 300-device test (#108)** has one composition, in CS 14: 200 devices
on 10 gateway channels, 80 single connections, 20 serial devices. This
contract adds what it asserts: test 35 on the gateway channels, test 12 with
the dead devices among them, and every live device's achieved
`period.<group>` within the tolerance CS 14 states.

## 16. What phase 2 implements

| Part | Section | `libscada-driver` (#104) | Modbus (#105, #106) | `scada-io` (#107) |
| --- | --- | --- | --- | --- |
| Frame protocol calls | 2.2, 2.3 | Calls them | Implements | n/a |
| HAL calls | 13 | Calls them | n/a | Implements |
| Threads, in-process queues, signals, logging queue | 2.4, 11.3 | Must | Inherits | Inherits |
| Channel watchdog | 2.6 | Must | Inherits | Inherits |
| Real-time tier | 2.5 | Must (for `scada-io`) | No: normal scheduler | Must |
| Session protocols, report-driven, helper threads | 2.7 | Room (helper queue: for unbounded I/O channels) | No | Helper for unbounded channels |
| Device states 0 to 6, identity | 3.5, 3.6 | Must | Inherits | States only |
| Several devices per channel, shared unit ids | 3.4 | Must | Must | n/a |
| Sample processing, golden vectors | 5.1 to 5.6 | Must | Decode | Decode |
| Device time from companions | 5.8 | Must | Must | n/a |
| Replay, cause, events lost | 5.7, 5.9 | Room | No | No |
| Scheduling, planning, pacing, keep-alive, side effects | 6.1 to 6.6 | Must | Plans | Poll groups only |
| Activities, scan groups, time sync | 6.1, 6.7, 6.8 | Room | No | No |
| Timeouts and frame time, serial lines, TCP rules, demotion, STALE, restart | 7 | Must | Must | STALE, HAL failure |
| Checks, kinds, value conversion, encodings, gateway select, expiry, results, no retry, rate limits, read-back | 8.1 to 8.11, 8.14 | Must | Encodes and classifies | Writes outputs |
| Native select, two-phase writes | 8.6, 8.8 | Room | No | No |
| Refresh; fail-safe writes of protocol drivers | 8.12, 8.13 | Room (phase 5) | No | n/a |
| Fail-safe state machine (8.13.2 to 8.13.4) for local outputs; start and crash | 8.13, 13.4 | The state machine, in the framework | n/a | Must |
| Generation change, restart, process start and stop | 9, 10 | Must | Inherits | Inherits |
| Diagnostics, logging | 11 | Must (rows marked phase 5 or room aside) | Reports | Reports |
| Reload | 12 | Must | `configure` | `configure` |
| Simulators | 14 | Test protocol | Must | Simulator backend |

The mandatory part of a phase 2 protocol is seven functions: `configure`,
`device_caps`, `point_caps`, `plan`, `encode`, `frame_state`, `decode`.

## 17. Boundaries with the configuration schemas contract

CS owns every key, default and validation code; this contract owns
behaviour. The sections of CS cited: 4.1 (common part and protocol part,
X-8), 4.6 (channel and device keys), 4.7 (point keys), 4.8 (identify), 5.3
(counters), 7.1 (areas), 7.2 (outputs), 10 (codes), 12.3 (owners and
queues), 12.5 (generated tags), 4.10 (shared keys and defaults), 4.11
(timeout), 7.4 (fail-safe keys), 13 (Apply), annex A (Modbus; A.4 read
ranges, A.5 write encodings), annex B (`io`), annex C (shapes).

| Id | Point | CS | This contract |
| --- | --- | --- | --- |
| B-1 | Point address | Common keys, protocol fragments, the Modbus fragments (annex A) | `configure` as the second validator (the same code in `scada-conf`); the raw sample and the processing after decode (5.1) |
| B-2 | Templates (X-8) | Option (b) now | The protocol sees only its binding |
| B-3 | Acquisition | `poll_groups`, `max_age`, `acquisition` (`poll` only in phase 2) | STALE (7.5), scheduling (6) |
| B-4 | Read rules | `read:` ranges per table and unit id: `no_read`, `atomic`, `exclusive`, `side_effect` | Planning and their meaning (6.3, 6.6) |
| B-5 | Outputs and commands | Output keys, kinds, `storage` (required), `write_limits`, `refresh` (setpoint only), `on_shutdown`, `on_control_loss`, `release` and `safe_state` with their domain, `failsafe_retry`, the generated `<output>.failsafe`, `native_select`, `termination_timeout`, `feedback`; the write encoding in `address`; the mode coding | Checks, kinds, conversion, results, fail-safe behaviour (8) |
| B-6 | Identity | `identify:`, `on_mismatch`, the pattern form | Comparison and `MISMATCH` (3.6) |
| B-7 | Sessions and secrets | `session:` reserved; a secret only as `{ secret: <name> }`, refused in phase 2 | Secrets never logged or in tags; a process may read only the secrets its own files reference |
| B-8 | Tag set | Process, owner and queue names (`io` and `io.scan`), ring capacity per owner from its tag count, the 126-source and 4,096-queue limits, the generated tags of section 11 | Which thread writes which tag (2.4, 11) |
| B-9 | Channels | `type`, `role`, endpoints reserved, `rs485` reserved, literal addresses only, `local_address` reserved | 3.4, 7.2, 7.3 |
| B-10 | Unit ids (X-4) | Overlap on (unit id, table, register); 0 to 255 on TCP, 1 to 247 on RTU and `rtu_over_tcp` | 3.4, 7.4 |
| B-11 | Timing and pacing | `timeout` (as defined in 7.1), `retries`, `busy_retries` (reads), `demote_after`, `backoff`, `reconnect`, `connect_timeout`, `keepalive`, pacing, `max_pending_writes`, `lost_after_timeouts`; the frame-time warning CW-608 | Their behaviour (6, 7) |
| B-12 | Apply | CS 13: the one sequence of an apply (13.4, 13.5: reload R1 to R3, generation change G1 to G6, a power cut or crash at each point), the watch on `active`, the check mode of each driver executable (13.1, O-17), one expanded file per driver stamped with `config_hash` and `config_id`, the file chosen by hash, idle drivers (13.7) | What the driver loads, compares and reports (10, 12) |

Secrets (B-7): **review by a person.** A secret is referenced by name and
fetched at connect from the secrets store (reference 13.3) through a
service that decides by the rule above. The framework passes it to the
protocol in a buffer it zeroes after the call; never logged, never in a
tag. Sessions with secrets are not in phase 2 (O-9, ruled 2026-11-23, recorded
in CS).

### 17.1 Codes of the framework's compile

CS 10.6 reserves CF-641 to CF-649 and CW-641 to CW-649 for the shared
driver framework when it compiles a process's expanded file (`configure`
and the framework's own pass, 10). They are a second line: validation
refuses the same trees first wherever it can, so a committed version meets
them only when validation and the framework disagree, and the check mode
(10) then reports them at validation. Each refusal is placed as validation
places it: at the device instance, with the template's line in a note.

| Code | When | Message |
| --- | --- | --- |
| CF-641 | A value outside its range or not allowed: a number outside the range of CS 4.6 or 4.7, an unknown word (`access`, `storage`, `on_mismatch` and the like), bits of a floating-point or string word, a bit name taken by another bit or a point of the device; and a device whose plan is refused, unless the refusal is OUT_OF_RANGE and its protocol names its own code (2.2, 0.71; #136 D-6, D-384: the Modbus protocol's is CF-650) | `{key}: {value} is not allowed`; for a plan `device {name} cannot be planned: {reason}` |
| CF-642 | A key the framework needs and does not default is missing: `period` or `priority` of a written poll group, `storage` of an `rw` or `wo` point | `{key} is missing` |
| CF-643 | A fail-safe entry its output cannot express (CS 7.4, 8.13), never the interim of R-22, which refuses no tree | `output {name}: {action} cannot be carried out` |
| CF-644 | A reference to something that is not on this driver (a target, a poll group, an enumeration, an area) | `{key}: {name} is not on this driver` |
| CF-645 | An enabled channel of a frame protocol whose stop budget (10) exceeds 62 s; placed at the channel | `channel {name}: stop budget {b} ms exceeds 62000 ms ({parts})`, where `{parts}` is `lists of several writes: {device} {ms} ms, ...` (each unit by its first device), `longest single write: {device} {ms} ms`, or both separated by `; `; milliseconds rounded up. On `rtu_over_tcp` it ends `; on rtu_over_tcp the rest of a forwarded answer has the time-out again` (7.1; 0.50) |
| CF-646 | An output whose target point has `invert: true` and an explicit write encoding (CS A.5: `value`, `values`, `on` and `off`, `mask`), on a frame protocol; placed at the output's `target` (0.41; #136 c69, D-363) | `output {name}: target {point} has invert: true and an explicit write encoding; give one or the other` |
| CW-641 | A warning: an enabled device of a frame protocol with `keepalive` on whose plan has no keep-alive request (6.5), so none is ever sent; placed at the device, given once the devices are planned (stage 7) (0.54; #136 D-8, D-383) | `device {name}: keepalive cannot be served: every request reads a side_effect or exclusive range or is part of a chain that cannot be read alone; no keep-alive is sent` |
| CW-642 | A warning: an enabled channel of a frame protocol where an output's list of writes holds its unit longer than the unit's shortest poll period, or than the shortest `idle_timeout` or `keepalive` of the unit's enabled devices (6.6): (n − 1) times the unit's write interval, n the writes of the unit's longest list. Once a unit, at that output (the first in the file's order on a tie), naming the shortest limit (on a tie the poll period, then `idle_timeout`); given once the devices are planned (stage 7) (0.77; #136 C-10, D-385) | `output {name}: its write list holds unit {id} for {held}, longer than {limit} {duration}`, where `{limit}` is `its shortest poll period`, `idle_timeout` or `keepalive`, and `unit {id}` is `device {name}` for a device that is a unit of its own; durations rounded up to the millisecond |

A refused plan is CF-641, `device {name} cannot be planned: {reason}`,
except an OUT_OF_RANGE refusal of a protocol that names its own code
(2.2; #136 D-6, D-384): the Modbus protocol's is CF-650 (CS A.6).

CF-647 to CF-649 and CW-643 to CW-649 stay reserved. A code is added here,
with a minor version, before the framework emits it.

## 18. Rulings of the product owner, 2026-11-23

The product owner ruled every open point of this contract and of CS on
2026-11-23: as drafted, on the committee's recommendation, with three
changes (X-5, O-12, and a value of its own for FAILED in
`<output>.failsafe`, 8.13.3). Decision D-103. One id per ruling across both
contracts: rulings shared with CS carry CS's id (O-n) and are recorded in
CS; this list cites them. The last column keeps the options not taken.

| Id | Section | Question | Ruling | Reason | Not taken |
| --- | --- | --- | --- | --- | --- |
| X-1 | 8.6 | Native select on a protocol the reference lists without one (6.4) | Native select per device and point; gateway select for the rest; Modbus native select room | Some Modbus devices have a select procedure of their own | Keep 6.4 literally |
| X-2 | 3.4 | Channel direction and role | `role: connect \| listen` reserved, `connect` only; client or master only | Room for listening devices without a server role now | Listening channels now; a server role |
| X-3 | 3.4 | Main and backup connections | A channel owns an endpoint list (room) | A device keeps one channel and one failure count | A device under two channels; none |
| X-4 | 3.4 | Device addresses on a channel (12.5) | Unit id per point; shared unit ids without overlap; shared failure count | Matches devices that answer on several unit ids and gateways sliced into devices | Slices as one device; sub-devices |
| X-5 | 8.12 | Refresh of setpoints and "no audit, no action" | Covered by the request's record; setpoint only; no automatic re-establishment; **a refused new request does not end the running refresh** (3 in `<output>.refresh`); a new request with an unknown outcome ends it (2) | The device keeps the last value it confirmed; refreshing either value after an unknown outcome could undo or resend a command | A record per refresh; no refresh; `scada-cmd` re-posts with a system user; a refused new request ends the refresh (0.4 draft) |
| X-6 | 5.9 | Replayed events | Deferred to the historian contract (phase 3) and the alarm contract (phase 7); sample fields kept as room | No phase 2 protocol replays events | (a) with STALE; (a') without; (b) historian only; (c) STALE plus a `replaying` tag |
| X-7 | 8.6 | Device windows shorter than the operator's select | Per output `at_select` or `at_operate`; `at_operate` needs a window of twice the request deadline (CF-716) | An operate never reaches a device after its window | Gateway select never longer than the window; a window check on measured times |
| X-8 | 4 | Per-protocol parts of a template | One `protocol:` per template on a protocol-free base; several later | One protocol per device in phase 2 | Several now; independent templates |
| X-9 | 8.13 | Safe or release value for remote outputs | The framework can do `hold`, `safe` and `release` | A remote output needs the same fail-safe actions as a local one | Stop refreshing only |
| X-10 | 2.2 | The protocol interface in phase 2 | A frame protocol: one request per call, the framework owns the exchange | Pacing, retries and writes-first are written once | The reference's `ProtocolDriver` |
| X-11 | 7.5 | STALE | "Not confirmed within `max_age`" | A value read again unchanged is still current | Literal: not refreshed |
| X-12 | 6.8 | Who sets device clocks | A framework activity, off by default, gated on the unit's sync; none in phase 2 | A unit with a bad clock never sets device clocks | Never |
| X-13 | 6.4 | Unservable pacing | A warning | The runtime comparison of periods alarms already | An error; an error above the smallest `max_age` (SCADA reviewer) |
| X-14 | 5.4 | Enumerated feedback | Double point INT64 0 to 3; `scada-cmd` compares enumerations (phase 5) | One tag keeps the two bits consistent | Two BOOL tags |
| X-15 | 4 | Vendor point lists | Generated files accepted by CS; importers outside the contract | Importers vary per vendor | An importer in phase 2 |
| X-16 | 8.3 | Settings and setting groups | A setting-group switch is a `trigger`; settings edits out of scope | A settings edit is engineering, not operation | Both out |
| X-17 | Annex A | Modbus functions 1 to 6, 15, 16 | The minimum set, with a per-device function list (CS) | Devices that lack a function still work | Literal |
| R-1 | 5.8 | Marking of a driver-stamped event time | LOCAL_TIME | The time is the unit's, not the device's | TIME_UNCERTAIN; both; none |
| R-2 | 5.6 | Change latches | The latch as its own tag in a side-effect range | No event is invented | Synthesised events |
| R-4 | 8.8 | `WriteResult.protocol_error` packing | `(reason << 16) \| raw`, computed in unsigned arithmetic, the reason table append-only | Within TD's "driver-specific"; no layout change | Raw code only; the reason in a tag |
| R-6 | 5.2 | SUBSTITUTED for a configured substitute and a value forced at the device | Accepted; not for `keep_last`; HMI text "substituted"; in effect since tag database 1.1 (#151), which widened the meaning of the flag; drivers set it for a configured substitute since 0.7 (#154); a value forced at the device is room until a protocol carries a value with a mark (#136) | The value is not measured; the journal tells an operator's entry apart | A companion tag |
| R-7 | 5.1 | Bit-identical scaling on both architectures | Floating-point contraction off for scaling and conversion code (D-98) | Equal values on both architectures | A tolerance in the tests |
| R-11 | 8.13.4 | Fail-safe writes not confirmed | Repeated with back-off while the condition holds, never to an unusable device; counted against write limits; FAILED after `failsafe_max_refusals` or a spent budget | A safe state sent once may be lost; repeats stay bounded | Sent once (0.2); repeated without end (0.3) |
| R-12 | 8.2, 8.14 | Commands to a demoted or refusing device | Refused (`DEVICE_UNAVAILABLE`); a `READ_NOW` on a demoted device is an immediate probe | A dead device answers at once instead of after a timeout | Attempted once with the device's timeout (0.1) |
| R-13 | 7.2 | RS-485 direction control | Not in phase 2: adapters and boards that switch direction themselves, or the kernel mode set at boot | No timing-critical direction switching in user space | The kernel's RS-485 mode set by the driver at open |
| R-14 | 9.2, 10 | A read in flight at a generation change or a stop | Abandoned; a write in flight never | A write's outcome must be known | Completed |
| R-15 | 7.3 | Consecutive timeouts as a lost connection | Only when the run spans every eligible unit of the channel; any valid answer empties it | One dead unit behind a gateway does not cut off the others | Close after n timeouts of any unit (0.2) |
| R-16 | 8.2 | `local_blocks_auto` and a local-panel input that is not GOOD | The driver refuses AUTO while the panel input is active or not GOOD (fail closed); an alarm on the input in phase 7 | Local control wins when its state is unknown | Allow AUTO while the input is not GOOD |
| R-17 | 7.3 | A close the driver makes itself (D-95) | Abortive close and immediate reconnect, keeping the other devices' state when it succeeds within `connect_timeout` | A late answer can never be taken for the next request | Mark every device COMM_FAIL on any close (0.2) |
| R-18 | 8.13.2 | When control counts as lost | AUTO, `scada-control` down, the grace over (`scada-control` seen up, an AUTO request accepted for the output, or `control_attach_grace`, default 60 s), and `after` passed | A boot or a new generation does not trip outputs; a control process that never starts does | No grace; only after `scada-control` was seen up |
| O-2 | 8.2 | AUTO writes while `scada-cmd` is down | Allowed on the stored mode AUTO when the mode tag's only defect is OWNER_DOWN: an exception to the rule of 5.2, written as such; TD 6.2 returns the stored value with the overlay | Automatic control does not depend on `scada-cmd` (reference 14.4) | Refused (fail closed, 0.1) |
| O-3 | 2.6 | A stalled channel restarts every channel of its protocol | Accepted for phase 2; separate processes per channel group reserved | Only the stalled thread may write its tags | Per-owner liveness first (#116) |

A later ruling, on 2026-11-29 (#104, D-182):

| Id | Section | Question | Ruling | Reason | Not taken |
| --- | --- | --- | --- | --- | --- |
| R-19 | 8.8, annex A | A gateway's 0x0B ("gateway target device failed to respond") on a write | TIMEOUT `NO_RESPONSE`: outcome unknown, not retried, awaits its readback, counts toward demotion, no close; 0x0A stays REJECTED `COMM_FAIL`; reads unchanged | The gateway forwarded the request: the write may have been carried out, and a retry can operate the output twice | REJECTED `COMM_FAIL` ("may retry") for both |

Rulings of 2026-12-01 (#104, the DI 0.9 questions; D-199):

| Id | Section | Question | Ruling | Reason | Not taken |
| --- | --- | --- | --- | --- | --- |
| R-20 | 8.12 | A refresh of an AUTO request while the panel is local | Check 6 runs before each AUTO refresh's first write, never between a list's steps; on failure the refresh ends (`<output>.refresh` 2, the end's record posted) and does not resume by itself | An erratum: R-16 refuses AUTO while local, and a refresh is AUTO's write | Refresh on, as the request was accepted |
| R-21 | 8.2 | An AUTO order queued before the panel went local | Check 6 again right before the first byte, as check 11 checks the expiry, never between a list's steps; on failure NOT_AUTHORISED `LOCAL_AUTHORITY`, nothing sent | Local control wins the moment it is taken | Execute what check 6 passed when it was taken |
| R-22 | 8.13, 8.12, 8.2 | Outputs whose fail-safe the driver cannot carry out yet, and outputs its protocol cannot write yet (0.15) | Load every valid tree and read everything; on an output with `on_shutdown` or `on_generation_change` other than `hold`, or with `refresh`, or an output its protocol cannot write yet (`held`, with its reason), `DIRECT`, `SELECT` and `OPERATE` are refused at check 3 (REJECTED `NOT_SUPPORTED`, nothing sent), `CANCEL` follows its rules, `READ_NOW` is allowed; the outputs are logged once at start; `on_control_loss` accepted, logged "not acted on until phase 6"; compile and check mode refuse nothing | Never run a configured safety action as `hold`, without refusing trees validation accepts | Refuse such trees at start |
| R-23 | 12 | A reload that changes an output's area authority | At the swap, end the AUTO selections and refreshes the new entry would refuse; OPERATOR and REMOTE selections are unaffected; a queued AUTO order is left to R-21 at its first byte; each thread takes the new entry at its own boundary; a new panel input is resolved before the swap and fails closed until GOOD | The smallest change that stays fail closed | End every selection and order of the output |

Shared with CS and recorded there: O-1 (a fail-safe action does not wait
for its audit record, 8.13.5), O-4 (the real-time tier in phase 2 and the
reading of the real-time rules for an I/O scan, 2.5), O-7 (literal
addresses for TCP channels, 7.3), O-9 (sessions with secrets out of phase
2, 17), O-10 (the communication heartbeat register of reference 14.4 not
served in phase 2), O-12 (option (b): remote switching outputs with a
`safe_state` of `off` or `on` default to `safe` after 30 s on control
loss, and to `hold` at an orderly stop, 8.13.1), O-13 (an apply reaches the services by their watch on the
active version, 10, 12), O-15 (no write groups, 8.5), O-16 (no
master-timed pulse, 8.3), O-17 (the protocol's `configure` run by
`scada-conf` through the driver's check mode, 10), O-18 (each writer
measures the generation-change limit itself, 8.13.1), O-19 (a hang of
`scada-tagd` during a tag-set change, 9.2), O-20 (nothing is promised after
the stop step releases a line, 13.4). CS records R-6, R-7 and R-13 as
well, citing this contract.

## 19. Differences from reference 1.1

Each was ruled on 2026-11-23 (section 18); reference 1.2 is changed to
match, so these are no longer differences from the reference in force.


1. The protocol interface is a frame protocol, not reference 6.1's
   `ProtocolDriver` (X-10).
2. Native select may exist on a protocol the reference lists without one
   (6.4; X-1).
3. A device may span unit ids, and devices may share one (12.5; X-4).
4. STALE means "not confirmed within `max_age`" (6.2; X-11).
5. Drivers write safe or release values to remote outputs (6.5 and 14.4
   give safe states to `scada-io`; X-9); a fail-safe action does not wait
   for its audit record (5.3, 8.2 step 8; O-1) and is repeated until
   confirmed (14.4 forbids retries of operator commands only; R-11).
6. Local outputs default to `safe` on shutdown and on loss of control
   (reference 6.5). Remote switching outputs with a `safe_state` of `off`
   or `on` default to `safe` after 30 s on control loss; remote outputs
   default to `hold` at an orderly stop, and the others on control loss (reference 14.4 had `hold` as the default for most
   process outputs; O-12).
7. A driver has a command thread besides its workers (6.1 names only
   workers), and a channel watchdog that ends the process: one stalled
   channel restarts every channel of its protocol (O-3).
8. AUTO writes continue on the stored mode while `scada-cmd` is down (8.1
   states only the mode comparison; O-2).
9. Commands to a demoted or refusing device are refused (8.2 check 8; R-12).
10. The driver enforces `local_blocks_auto` for AUTO requests and fails
    closed on a BAD local-panel input (8.3 of the reference gives the
    switch, not its enforcer; R-16).
11. Reference 4.3 puts "any driver assigned to a fast poll group" in the
    real-time tier; phase 2 has only `scada-io` there, and synchronous scan
    groups (6.2) are later (O-4).
12. A driver may refresh a setpoint (8.12) beside `scada-control`'s refresh
    of reference 7.2 step 3; an output uses one of them.
13. The communication heartbeat register of reference 14.4 is not served in
    phase 2 (O-10).
14. Host names are not accepted for TCP channels in phase 2 (O-7).
15. A commit reaches a driver by its watch on the active version, not by a
    reload signal (reference 5.5; CS 13).
16. Master-timed pulses and write groups are not in phase 2 (O-15, O-16).
17. Ruled by the product owner on 2026-12-07 with 0.14 (#287): the HAL has two
    lifecycle calls, `open_channel` and `close_channel`, outside the cycle,
    besides reference 6.5's four exchange calls (13.1, 13.5). They are the
    place of 13.4's `at_start` and release, and of a channel's open state.

## 20. Change log

| Version | Date | Change |
| --- | --- | --- |
| 0.1 | 2026-11-22 | First draft (issue #99, P2-02), from the outline in `docs/contracts/README.md`, reference sections 6, 8.1 and 14.4, TD 1.0, issue #84, and the device survey of 2026-11-22 (not in the repository). Decisions D-81 to D-92 |
| 0.5 | 2026-11-23 | Rulings of the product owner (section 18, D-103): every open point as drafted, with three changes. A refused new request no longer ends a running refresh; a request with an unknown outcome does, and `<output>.refresh` 3 shows a refresh on an older value (8.12, X-5). Remote `single` and `double` outputs with a `safe_state` of `off` or `on` default to `safe` after 30 s on control loss, and every remote output to `hold` at an orderly stop (8.13.1, O-12). `<output>.failsafe` 3 for FAILED (8.13.3). Tests 37, 44 and 45. Markers of open rulings removed; status accepted for phase 2 implementation; reference 1.2. Migration: none (no implementation yet). |
| 0.6 | 2026-11-23 | With configuration schemas 0.6 (#100): an integer target takes no `divide_by` above 1, no decimal `gain` or `offset`, and no `exponent_from` (CS 4.7, CF-517; `divide_by: 1` is integer), so the integer path of 8.4 covers no `scale` and integer `gain` and `offset` only. Migration: none (no implementation yet). |
| 0.7 | 2026-11-26 | Issue #154 (P2-15, D-145), with tag database contract 1.1 (#151): the header and TD cite 1.1; 5.2 and R-6 no longer wait for 1.1: a driver writes a configured substitute UNCERTAIN with SUBSTITUTED, the flag stays on every write that keeps that value and does not pass to a dependent point through a companion, and row 4 no longer lists SUBSTITUTED; 2.5 no longer names TD 1.1 for the wake-only form of #116. Migration: a consumer that took SUBSTITUTED from a driver as "entered by a person" uses the journal record (TD 1.1 migration note); nothing read the flag from a driver before. A value forced at the device is room only, not built: no protocol carries a value with a mark yet (#136). |
| 0.8 | 2026-11-29 | Ruling R-19 of the product owner (#104, D-182): a gateway's 0x0B on a write is TIMEOUT `NO_RESPONSE`, not REJECTED `COMM_FAIL`; 0x0A on a write and every gateway answer to a read are unchanged. 2.2 adds the decode kind `TARGET_SILENT` (forwarded, no answer) beside `UNREACHABLE` (not forwarded); 7.4, 8.8 and annex A say so; test 46. Migration: a protocol maps 0x0B (or its own "forwarded, no answer") to `TARGET_SILENT` instead of `UNREACHABLE`; a requester that retried a REJECTED `COMM_FAIL` after a 0x0B now gets TIMEOUT `NO_RESPONSE` and reads the feedback first. No protocol of the project decodes a gateway answer yet (the Modbus drivers are #105 and #106); `libscada-driver` and the test protocol follow in the same slice (#104, PR 214). |
| 0.9 | 2026-12-01 | With configuration schemas 0.11 (#102, approved by the product owner): 17.1 lists the codes of the framework's compile in the block CS 10.6 reserves, CF-641 (a value out of range or not allowed), CF-642 (a missing key the framework does not default), CF-643 (a fail-safe entry its output cannot express) and CF-644 (a reference not on this driver), each placed as validation places it; CF-645 to CF-649 and CW-641 to CW-649 stay reserved (#104, D-199). Rulings of the product owner of 2026-12-01 (R-20 to R-23): check 6 before each AUTO refresh's first write, ending the refresh on failure (8.12, an erratum to match R-16); check 6 again for an AUTO order right before its first byte (8.2 check 11); outputs whose fail-safe cannot run yet refuse every command and are logged at start, and no tree is refused for them (8.13, 8.2); a reload that changes an output's area authority ends only what the new entry would refuse (12). Migration: no key, default, validation code or `config_hash` changes, and no tree validation accepts is refused. A requester sees two new refusals: NOT_AUTHORISED `LOCAL_AUTHORITY` for an AUTO order whose panel went local while it was queued, and REJECTED `NOT_SUPPORTED` for a `DIRECT`, `SELECT` or `OPERATE` to an output of R-22 until its fail-safe is carried out. A refreshed AUTO setpoint stops refreshing (`<output>.refresh` 2) when its panel goes local, and an operator writes it again. In `libscada-driver`: R-22's refusal comes with slice 8a-2c-2 of #104 (the outputs' fail-safe data) and its start log with 8a-3 (the load at start); R-21 with a slice of the command path after 8a-2c-2; R-20 with the refresh slice (8.12); R-23 with the reload slice. No driver reads the expanded file before 8a-3. |
| 0.9 (erratum) | 2026-12-03 | Editorial, no version bump and no change of behaviour (the lead's ruling Q6 on #104, D-214): the row "Device disabled, failed, in local mode" of the table in 5.2 ("What does not fit the frozen tag database") reads as a device that reports itself so; a device disabled by configuration is written BAD with NOT_INIT, as 3.5 and 12 say. |
| 0.9 (erratum) | 2026-12-06 | Editorial, no version bump and no change of behaviour (the lead's rulings on the review of PR 291, D-235): conformance test 24 asks what 7.3 gives, an abortive close before the result, TIMEOUT `NO_RESPONSE` (executed or not unknown), a reconnect and no second send, and says that bytes the device's stack has already acknowledged can still be executed late; it no longer promises that the device never sees the frame. Check 8 of 8.2 names `initialising` among the states answered `DEVICE_UNAVAILABLE`, as its condition column already refused `INITIALISING` before the identity check. |
| 0.10 | 2026-12-06 | The writer rule for the pair `config_id` and `config_state` (10, #289), with configuration schemas 0.19 (13.5): a `config_id` that changes goes through 0 (0, the state, then the new id); a state alone for the `config_id` already written is written alone; at start `config_id` 0 is written before any state; a failed write ends the change, and the next change starts again from the 0. Approved by the product owner on 2026-12-06 (#289). **Migration:** none (the code already implements it: `libscada-driver` in PR 290, the reader in PR 288). |
| 0.11 | 2026-12-06 | The committee's ruling on the string-sample bound (#293, PR 295; the owner delegated the decision, contract change included; D-238): 5.1 bounds the decoded text of one answer's STRING VALUE samples by the device's decoded-text bound, `max_decoded_text_bytes` of 2.8, which defaults to `max_frame_bytes` and is at most 1 MiB (a larger one is refused when the channel starts, or at a live reload); the sample past the bound and every later STRING VALUE sample of the answer are written BAD (OUT_OF_RANGE) and counted in `sys.dev.<device>.invalid`, the other samples as usual, and the answer is not BROKEN; 11.3 lists the record. Migration: a protocol that produces more decoded text per answer than its frame holds must declare a decoded-text bound. Existing protocols (Modbus, the test protocol) declare nothing and are unaffected. |
| 0.12 | 2026-12-07 | Issue #299 (D-250), approved by the product owner on 2026-12-07 (#299): an allocation failure in a protocol's `configure` or `plan` is returned as RESOURCE_EXHAUSTED, never thrown, and the framework treats it as out of memory, not as a refusal of the file: retried after the back-off at the start (10), and at a reload the reload is refused while the running configuration stays (12) (2.2). The framework's `plan_blocks` is `noexcept` and returns RESOURCE_EXHAUSTED with an empty plan. **Migration:** a protocol's `configure` and `plan` return RESOURCE_EXHAUSTED on allocation failure and never throw; a `plan` built on `plan_blocks` passes its status through; no signature change. A protocol that already catches at its call site, as 2.2 required, changes nothing; one that let `std::bad_alloc` reach its `noexcept` function terminated the process and now must catch. `plan_blocks` is `noexcept` and returns RESOURCE_EXHAUSTED. The test protocol and `libscada-driver` follow in the same change; the Modbus drivers (#105, #106) are written to it. |
| 0.13 | 2026-12-07 | Approved by the product owner on 2026-12-07 (#105; the committee's recommendation on the added lines). 11.3: the record `channel not run` (D-244), for a channel a protocol declares not runnable in `configure` (`CompiledChannel::not_run`); its points are written as a disabled channel's, `state` 0, and commands to its outputs are refused CONFIG_MISMATCH. 12: a channel enabled or disabled goes through the detach and reattach, not live, as the framework has done since D-222 (the owner's (b)); the table said live. A device stays live. **Migration:** none; no deployed configuration has a channel a protocol cannot run, and the reload behaviour of 12 is the framework's since D-222. 2.2, 5.1, 5.5 (#302's slice, D-255): STRING samples may view a per-channel decode text buffer (2.2), sized from the devices' decoded-text bounds above `max_frame_bytes`; each STRING sample's bytes are checked to lie in the frame or the buffer's used part (5.1); the running sum holds each device to its own bound wherever its text lies (5.1); a chain's STRING samples are copied at the end of each answer into the device's chain text room (5.5), which also ends a hazard of frame views in chains (#302). **Migration:** a protocol that decodes text which is not a view of its frame declares a decoded-text bound above `max_frame_bytes` and writes the text into `SampleSink::text_buffer()`, marking it with `text_used`. Protocols whose text is a view of the frame (the test protocol; Modbus `ascii` and `utf8` with `byte_order: big`) declare nothing and are unaffected; their buffer is empty. |
| 0.14 | 2026-12-07 | Issue #287 (D-251), approved by the product owner on 2026-12-07 (#287; the committee's recommendation on the added lines). 13.5 gives the HAL interface of `libscada-driver` as C++, as 2.2 does for a frame protocol: `describe_channels`, `read_inputs`, `write_outputs` and `set_safe_state`, plus the lifecycle calls `open_channel` and `close_channel` (19, difference 17; 13.1 amended); `HalChannelState` as a base class that `open_channel` creates and the framework owns and hands over; write results OK, REFUSED, NOT_WRITTEN and UNKNOWN, and their mapping to order results and fail-safe states; a point named by its index within the channel; where the compiled `io` data lives, with the framework's refusal of an output left without `at_start` (CF-642); the cycle order (`set_safe_state` before `write_outputs`; a line with a fail-safe write due is left out of `write_outputs`); a channel that cannot be opened; stop, reload and the stop step through the same calls; the HAL calls as the scan cycle's only system calls (non-blocking, on descriptors `open_channel` opened); the time bound per backend, with slow buses on a helper with a deadline; `at_start` in the line request itself; ABSENT (ENOENT, ENODEV; retried at the channel's maximum back-off outside the cycle, logged once per change) and FAILED (every other error; retried at the channel's back-off); the cycle not touching a channel until its open has succeeded, the state handed over by one release store read with acquire; devices found by a stable identity; crash safety resting on the hardware (13.4). **Migration:** none for frame protocols. `scada-io`'s backends (#107) implement 13.5. CS annex B is to name, per binding, the level of a line no process drives. |
| 0.15 | 2026-12-08 | Approved by the product owner on 2026-12-08 (#105; the SCADA and Linux systems reviewers' recommendation, W1; D-258). 8.2 check 3 and the R-22 row: an output its protocol cannot write yet (`held`, `CompiledOutput::held`, a reason the protocol sets in `configure` from the output's digested keys alone, fixed text of the protocol) refuses `DIRECT`, `SELECT` and `OPERATE` with REJECTED `NOT_SUPPORTED` and nothing sent; `CANCEL` follows its own rules and `READ_NOW` stays allowed; check 3 tests only whether the reason is empty. Such an output is never written: a fail-safe write of it is not attempted, nor any `at_start` write, and each is logged as one that cannot be carried out. 11.3: the record `output held`, with the protocol's reason, and the fail-safe actions of a held output named as ones that cannot be carried out. The Modbus driver holds every output until #105's write slice. **Migration:** none for configurations: no key, default, validation code or `config_hash` changes, and no tree validation accepts is refused. A requester sees REJECTED `NOT_SUPPORTED` for a command to an output its protocol holds, the refusal R-22 already gives. |
| 0.16 | 2026-12-08 | Issue #287, slice 287-b2 (D-265), approved by the product owner on 2026-12-08 (#287; the committee's option (a)). 13.3: a new allowed call of the scan thread, a `write` of 8 bytes to the command thread's eventfd, at most one per cycle and only when the cycle posted an outcome; `EAGAIN` is not retried; the `read` of the order eventfd is one per channel per cycle. 13.2: a local write whose result is UNKNOWN answers TIMEOUT `NO_RESPONSE`, and its target's tag goes BAD with COMM_FAIL keeping its last value until a later write settles it. **Migration:** none. It only adds an allowed call and a result rule; no key, default, interface or earlier result changes. 0.15 is #105's (W1). |
| 0.17 | 2026-12-08 | Issue #308 (D-271), ruled by the product owner on 2026-12-08 ([#308](https://github.com/Malekkz/MBox/issues/308#issuecomment-7522489381)): a refused region counts as down, and each process publishes its refusal state as a system tag and logs when it rises. 11.1: an 8th process signal, `regions_refused` (UINT64), `refused_now` of TD 2.2, written when it changes and read at every heartbeat. 11.3: the record "regions refused" when it rises. Configuration schemas contract 0.21 generates the tag. **Migration:** a driver of this version refuses a tag set without the tag, as for any missing system tag of 11.1 (D-146). At the first start after the upgrade, `scada-conf --observe` commits the active configuration again with the new tags (CS 0.21, 13 step 3, origin `generated`). The drivers start once its generation change is applied, with no manual step. |
| 0.18 | 2026-12-09 | The superseding limit (8.13.2, 8.13.3): an accepted request ends control lost and holds it off for the longer of `after` and the owner's `heartbeat_timeout_ms`, or until rule 1 or 2 stops holding; then control lost may start again with no newer accepted request. Before, the hold lasted until rule 1 or 2 stopped holding, so one stale AUTO request from a dead controller held the fail-safe action off indefinitely (the SCADA review of the 287-c2 plan). Ruled by the product owner on 2026-12-09 (#287; D-276). **Migration:** no key, default, code or `config_hash` changes. A local output whose controller stays down after an accepted request goes to its `on_control_loss` action once the hold has passed: at most the owner's heartbeat timeout (500 ms by default for a real-time process) after the request when `after` is shorter. `libscada-driver`'s fail-safe table takes the timeout from the host's `scada_proc_status` read, 3 s when it is not known. No remote output acts on control loss before phase 6. |
| 0.19 | 2026-12-12 | Ruled by the product owner on 2026-12-12 (#364 part 2; D-278). 2.2: `reason` `REJECTED_MODE` on a read's whole-answer `DEVICE_INVALID` marks an answer that refuses service; only marked answers count toward `REFUSING`; Modbus marks exception 04 only (annex A). 3.5 and 7.4: a full poll period of refusals after `startup_grace` makes a device `REFUSING`; it is probed at `backoff` within the probe budget, as a demoted device; the first answer that is not a refusal recovers it to `INITIALISING` (identity check, `startup_grace`), never straight to `RUNNING`; a demoted device whose probe is refused recovers to `INITIALISING`; a lost connection keeps `REFUSING`. 3.6: a refusal on an identity read is no verdict, no `MISMATCH`. 8.2 check 8 and 8.14: a `READ_NOW` on a refusing device is a probe; every other command to it stays REJECTED `DEVICE_UNAVAILABLE`, and fail-safe writes stay PENDING (8.13). 11.3: the records "device refusing service" (WARNING, `driver-device-refusing`) and "device serving again" (NOTICE, `driver-device-serving`), once per episode as the demoted and recovered pair; a demoted device recovered by a refused probe logs "recovered" only at its first answer that is no refusal, and none if it becomes `REFUSING` first. **Migration:** none: no key, default, code or `config_hash` changes. A protocol that set `reason` on a read's `DEVICE_INVALID` must leave it 0 unless the answer refuses service; no protocol in the tree did. A device that refuses service for a full poll period, which before stayed `RUNNING` with BAD points, is now `REFUSING`, with the same tag qualities, and is probed instead of polled. |
| 0.20 | 2026-12-13 | Ruled by the product owner on 2026-12-13 (#105, choice 2 of the Modbus write slice; D-285). 2.2: `DecodeResult::Kind::ECHO_MISMATCH`, a write's answer of the normal form whose echo of the request (address, value or quantity) differs, with what was sent and echoed in `DeviceState::echo`; the framework treats it exactly as `BROKEN`: TIMEOUT `NO_RESPONSE` (8.8), an abortive close on a stream (7.3), counted as a broken answer, never sent again, except the fail-safe repeat of 8.13.4, as after a write time-out; on a read it is `BROKEN` with no record. 11.3: the record `driver-write-echo-mismatch` (WARNING; SENT, ECHO and COUNT) under the per-device rate limit. No new tag. Migration: none for a protocol that never returns `ECHO_MISMATCH`; a protocol that compares a write's echo returns it, filling `DeviceState::echo`, in place of `BROKEN`. |
| 0.21 | 2026-12-13 | Ruled by the product owner on 2026-12-13 (#105, the systems review of PR 399; D-286, amended the same day). 10: the stop budget of a frame protocol's channel is 2 s, plus each unit's longest write list of more than one step, plus the channel's longest single-step write, each at most the 60 s request lifetime (8.7); before, it was 2 s plus each unit's longest list, single writes included (D-181), so that a gateway of two units of 60 s single writes needed 122 s for one write in flight. The stop budget must not exceed 62 s, which validation enforces with CF-645. 17.1: CF-645. **Migration:** no key, default or `config_hash` changes. A channel whose stop budget exceeds 62 s, accepted before, is refused at validation (CF-645, CS 0.23): lower `write_timeout` or split the channel. A channel with single writes on several units logs a lower `STOP_BUDGET_MS` at start; its stop waits no longer than the write that can be in flight. A Modbus channel, whose writes are single steps, is never refused. |
| 0.22 | 2026-12-12 | Ruled by the product owner on 2026-12-12 (#147; D-283). 6.2 step 3 is split: 3a serves the answering requests in the order before; 3b serves failing requests (whose failure 7.4 counted, after their retries) round robin, oldest last attempt first, with a share of the line of at least and at most 1/(1 + `R`), `R` = 4, a contract constant. A failing request is passed over in its cycle and its device's other requests go on; a retry stays in its request's class (7.1). The bounds of an answering and a failing request, and of the first round after a common death, are stated. 8.13.4: an order to a failing target, fail-safe writes included, goes at the head of 3b, at most 5 s later with the defaults on a connected line; its target is failing when its own point is COMM_FAIL, or, for a point never read, when its unit's count is above 0. 3.4, 7.4, 12: as above. **Migration:** no key, default, code or `config_hash` changes. A dead unit holds at most a fifth of a busy line instead of all of it until it is demoted: a live unit's worst gap after a common death of 50 of 250 units falls from 102.8 s to 65 s, and to 2.6 s once their requests are failing; dead units are demoted later (864 s, 467 s before); the probe and recovery bounds of 7.4 are unchanged. A live unit with all the attempts of one poll lost waits its turn among the failing requests (20 % frame loss among 50 dead: COMM_FAIL up to 115 s, 101 s before). An order to a failing target waits up to 5 s more on a connected line, then goes as step 2; across a closed TCP connection it waits under the reconnect and expiry rules as before. |
| 0.23 | 2026-12-14 | Ruled by the product owner on 2026-12-14 (#382; D-290). 7.3: how long the run of consecutive timeouts takes when every unit of a connection falls silent, about (1 + `retries`) x `E` x (`timeout` + `q`), up to (1 + 1/`R`) more with the share of 6.2 step 3b, pinned by a performance test, and that the points go COMM_FAIL in the first round, by D-140's J2, long before the close; the lost connection by the run applies the rules of a lost connection at once, as D-139 and the code do, and is taken out of the closes that keep tags and states. **Migration:** none; no behaviour, key, default, code or `config_hash` changes: the text now says what the driver does. |
| 0.24 | 2026-12-14 | Ruled by the product owner on 2026-12-14 (#106, item (a); D-288), with configuration schemas contract 0.24. Annex A and B-10: the unit ids of an `rtu_over_tcp` channel are 1 to 247, as on RTU; before, 0 to 255. Its frames reach a serial bus behind the gateway, where 0 is a broadcast and 248 to 255 are reserved. The Modbus driver's `configure` refuses such a unit id (CF-641) and its `encode` refuses to send one in RTU framing. **Migration:** as CS 0.24: give such a device the unit id its gateway serves, from 1 to 247. No `rtu_over_tcp` channel has run before #106 (D-244), so no running configuration changes. |
| 0.25 | 2026-12-14 | Ruled by the product owner on 2026-12-14 (#301; D-292). 10: a failure that passes is not a refusal, at the start and at a reload alike: the load's failures that pass (I/O, memory, descriptors, a file changed while read, RESOURCE_EXHAUSTED from `configure` or `plan`), the framework's allocation failures on the reload path, a loader that cannot be started, the command thread's refusal of an overlapping reload (D-217), and a running file not held because the store's open met an I/O error or exhaustion (any other store-open failure is a refusal), memory or descriptors ran out, or its open or read met an I/O error keep `config_state` 0 with the new `config_id`, log one `driver-load-retrying` per reason, and are retried after the back-off; at a reload the running configuration stays and `active` moving drops the retry. Behind the detach of a reload through the memory bound such a failure (a load, or a start out of memory) is not retried: the running configuration is loaded again, state 0 stays with the new `config_id` until the running configuration's start writes its own `config_id` with state 1, one NOTICE `driver-reload-not-applied`, and the version waits for `active` to move; a start failing there for another reason is a refusal. `config_state` 2 stays for a real refusal, at the first try or a retry. 2.2 and 12 follow: an allocation failure in `configure` or `plan` at a reload is retried, no longer a refused reload. **Migration:** none for a protocol; `scada-conf` reports `incomplete` (CS 13.6) instead of `failed` for a driver whose load keeps failing for a reason that passes, and a log reader that took `driver-config-refused` with `CASE="unreadable"` or `driver-reload-refused` for such a failure now finds `driver-load-retrying` (NOTICE, with CONFIG_ID and REASON), and one that took `driver-reload-refused` FALLBACK=1 for a load failure behind the memory bound's detach now finds `driver-reload-not-applied`. |
| 0.26 | 2026-12-14 | Ruled by the product owner on 2026-12-14 (#106, the stale-frame WARNING of slice r-3b; D-288). 0.25 is held by #301. 2.2: `FrameState::received_unit`, the unit id a STALE frame carries, or none; the protocol fills it on STALE when the frame tells its unit (Modbus RTU framing, on a serial line or through a gateway), and leaves it none when it does not (a Modbus TCP answer of an older transaction id). 7.2 and 11.3: each STALE frame is logged, the record `driver-stale-frame` (WARNING; CHANNEL, DEVICE the device whose request waited, EXPECTED_UNIT that request's unit id, RECEIVED_UNIT when the frame has one, and COUNT) under the per-device rate limit; before, a STALE frame was dropped and counted (`stale_frames`) only. No new tag. **Migration:** a protocol that leaves `received_unit` unset is unchanged but for the record, which then has no RECEIVED_UNIT; a protocol whose STALE frames carry a unit id fills it. A Modbus TCP channel whose peer answers late now logs the record, at most one a period per device. No key, default or `config_hash` changes. |
| 0.27 | 2026-12-15 | Ruled by the product owner on 2026-12-15 (#106 Q15, option A; D-288). 7.2 and 11.3: at each open of a serial port the driver reads its RS-485 settings with TIOCGRS485 and logs `driver-serial-rs485` (NOTICE): CHANNEL, PORT, RS485 `on` (with RTS_ON_SEND, RTS_AFTER_SEND and DELAYS, the two delays in one field, as a record holds at most eight, D-15), `off`, `not supported` (ENOTTY or EINVAL) or `unknown` (another errno), with ERRNO `NAME: text` for the likely errnos or `errno <n>`, and COUNT; a path longer than a field (96 bytes) is cut in PORT and named whole in the message. It never sets them. The record is under the rate limit of 11.3, and is the one record whose summary carries fields, those of the latest open: so that a port reopened within the period (a replugged adapter) shows its settings within 10 s, while a flapping port stays bounded (the lead's ruling on the rate limit). **Migration:** a serial channel's journal gets one NOTICE per open, at most one record and one summary per 10 s; nothing else changes, and nothing is written to the port. No key, default or `config_hash` changes. |
| 0.28 | 2026-12-19 | Ruled by the product owner on 2026-12-19 (#309, option A; D-306). 11.2 and 11.3: the counts per exception code are the record `driver-device-exception` (WARNING; CHANNEL, DEVICE, CODE the protocol's code in two upper-case hex digits, COUNT), for every answer with a protocol code (`raw` not 0), 04 included, on reads, writes and probes; 06, 0A and 0B appear in it while the tags count them in `refusals`, not `exceptions`. It is under the rate limit of 11.3 per device and code: the first record of a code at once, then a summary per 10 s with its CODE and COUNT. Codes 01 to 0B have a limit each; every other code shares one per device, whose record gives the code of its answer and whose summary gives the latest such code with the COUNT of all of them, so it can stand for several codes. The record is also bounded per channel, at most one record or summary per 10 s, and a summary's COUNT includes the answers that bound held back. At a stop, the channel's held summaries go as one record with CHANNEL, DEVICES, CODES and COUNT, and no DEVICE or CODE. The `exceptions` and `refusals` tags are unchanged. **Migration:** a device that answers with exception codes now logs one WARNING per code at once and at most one summary per code per 10 s, and a channel at most one of these per 10 s; nothing else changes. No key, default, tag or `config_hash` changes. |
| 0.29 | 2026-12-19 | 0.28 is held by #309. For `scada-io` (#107; D-305, D-307). 11.3: the records of local I/O by `MESSAGE_ID`, with their levels and fields: `io-scan-realtime` (emitted by the scan worker since #287, D-252), `io-simulated` (new: a WARNING at every start per simulator channel, with configuration schemas 0.26's CW-664), `io-channel-open`, `io-failsafe`, `io-failsafe-unjournalled`, `io-hal-disagrees`, `io-failsafe-not-applied`, `io-failsafe-stop-failed`, and the stop step's `io-safe-loaded`, `io-safe-not-loaded`, `io-safe-channel`, `io-safe-not-carried-out`, `io-safe-write-failed` and `io-safe-done` (emitted by `libscada-driver` since #287, D-254 and D-274, and named in 11.3 only by what they say until now). `io-failsafe-stop-failed` is now ERROR, as `io-safe-write-failed` is (it was WARNING): it is produced only by a spent write budget, and the stop step skips every output with `write_limits`, so nothing retries it (the committee, D-305); `io-failsafe-not-applied` stays WARNING, since the stop step retries that write. `io-failsafe-end-failed` (ERROR) is new: an `on_shutdown` write that failed when a channel was ended without a process stop, which nothing retries. 14: the `scada-io` simulator: a shared state of fixed layout made by the control tool `scada-io-sim`, found through `SCADA_IO_SIM_STATE` for simulator channels only and checked at open (link, owner recorded in the header, size, counts) and at each use of a shared position, atomics only in the cycle, the control tool's faults, and the write report: one ring per channel written only by the thread serving it, the stop step's writes only once `scada-io` is gone (its lock on the state file), and a sequence number per slot that shows a torn write. **Migration:** no `scada-io` ran before #107; the records already emitted by the library keep their ids and fields, and a journal filter can now name them. `io-failsafe-stop-failed` is logged at ERROR (priority 3) instead of WARNING (4), so a filter by priority at ERROR or above now shows it. `io-simulated` is new and appears only for a simulator channel. No key, default or `config_hash` changes. |
| 0.30 | 2026-12-19 | Ruled by the product owner on 2026-12-19 (#475 a, option A; D-314; https://github.com/Malekkz/MBox/issues/475#issuecomment-7876239562). 11.3: the device, channel and exception records of a driver process are bounded by a budget of P = 750 records per 10 s, a constant, shared out at each start as B = max(1, ⌊750/N⌋) per channel and window of 10 s; the main thread's records and the stop record are outside it. Two classes, first records and summaries, each oldest first, take turns when both wait (one window each at B = 1, half each above). A record over the budget, or with the queue full, waits and is not dropped: events join a waiting first record, which gives the latest details. A record that waited gains `LAST_TIME_US`, and `FIRST_TIME_US` when COUNT is above 1, as fields while one is free, else in the message (an identity mismatch's first time, and both times of `driver-serial-rs485`). A live reload carries the channel's window over, and gives what the old log holds as one `driver-held-at-stop` record with REASON `reload` (before, a reload lost those counts). At a stop, one `driver-held-at-stop` record per channel (CHANNEL, REASON, KINDS, DEVICES, RECORDS, COUNT, EXCEPTIONS) gives what is held, outside the budget. This replaces 0.28's bound of `driver-device-exception` per channel and its stop record ("exceptions answered, held at the stop"), which has had no consumer. **Migration:** records over a channel's budget are delayed, never lost: 247 devices demoted at once on one channel log the last demotion after about 41 min at B = 1, 21 min at B = 2 (the default 300 channels) and 40 s at B = 75; with summaries waiting, 82 min, 41 min and 70 s; the pathological case, every device, kind and code of a full channel, about 15.8 h, 7.9 h and 13 min (11.3's table). State changes take turns with summaries instead of waiting behind them. The status tags stay current throughout. Every summary now carries `LAST_TIME_US`, and `FIRST_TIME_US` when its COUNT is above 1. The stop logs one `driver-held-at-stop` per channel with held records instead of each held summary, and a live reload one per channel with held records, which waits for room in the queue, where it lost them before. A full thread queue no longer drops a device or channel record while the driver runs. No key, default, tag or `config_hash` changes. |
| 0.31 | 2026-12-21 | Ruled by the product owner on 2026-12-21 (#107: option A, https://github.com/Malekkz/MBox/issues/107#issuecomment-7904933459; the cap at 100 ms, https://github.com/Malekkz/MBox/issues/107#issuecomment-7916054456; D-317), with configuration schemas 0.27. 13.1: `scada-io`'s scan period is `process_settings.scan_period` of its expanded file. Validation computes it as the shortest control task period capped at 100 ms, or 10 ms with no task. Nothing in `scada-io` sets it. A file without it, or with it outside the form `[1-9][0-9]*ms` or 10 ms to 100 ms, is refused (10), with no exit. At a start, no channel runs and `config_state` is 2. At a reload, the running configuration stays in force with its scan and lines (12). The scan watchdog of 13.1 counts in this period. 13.1 and 12: a change of the scan period alone is a live re-time at a cycle boundary through the reload's swap, not a detach and reattach. The next wake is the last plus the new period. The straddling cycle's watchdog is 3 × max(old, new) + 1 s. No channel ends, no line moves, nothing is written, and every state and tag carries over. Filters use the time between samples. The change is logged at NOTICE as `io-scan-retimed`. **Migration:** no released build has run `scada-io`. An `io` file written before configuration schemas 0.27 has no `scan_period` and is refused: commit the tree again before installing a `scada-io` (configuration schemas 0.27). Protocol drivers do not change, and no tag or `config_hash` changes; the record `io-scan-retimed` is new. |
| 0.32 | 2026-12-21 | Ruled by the committee at the product owner's request on 2026-12-21 (#432, #442; D-320). 10 and 11.3: a load or reload that keeps failing for a reason that passes, a reload not applied after the detach until `active` moves, and the start's idle on a store whose open meets an I/O error or exhaustion log the WARNING `driver-load-failing` (CONFIG_ID, REASON, COUNT, FIRST_TIME_US) 10 min after the first failure and every 10 min after, and the NOTICE `driver-load-failing-ended` (OUTCOME, COUNT, FIRST_TIME_US) at the end of an episode that logged one; the status text starts with `load failing since <UTC time>; ` meanwhile. 10: at the start, a store present but unusable (FAILED_PRECONDITION: a link loop, a path too long, not a directory; PERMISSION_DENIED) is refused: the driver attaches, writes `config_state` 2 with `config_id` 0, logs `driver-config-refused` CASE `store_unusable`, opens the store again every 5 s without logging, and starts once it can. A missing store, an I/O error or exhaustion still idle. 11.3 lists the CASE values. **Migration:** none for a protocol. A CASE consumer treats an unknown value as a refusal; `scada-conf` still reports `incomplete` for a driver whose store is unusable (`config_id` 0 is never a report, CS 13.5 R3), now naming it with `config_state` 2 where the driver was not attached before; a log reader that took `driver-idle-no-version` with the code FAILED_PRECONDITION or PERMISSION_DENIED for that case finds `driver-config-refused` CASE `store_unusable`. The new records are WARNING and NOTICE on the main thread, at most one per 10 min. Conformance tests 30 and 31 do not change: neither covers the start's store open. No key, default, tag or `config_hash` changes. |
| 0.33 | 2026-12-21 | Ruled by the committee at the owner's request (#459, option A; D-322; https://github.com/Malekkz/MBox/issues/459#issuecomment-7916307536). 0.31 is #107's scan period (PR 488) and 0.32 is #432/#442's load warnings (PR 493). 7.3: a read of a `side_effect` range that times out closes the connection on `rtu_over_tcp` too, abortively, as on `tcp`: request bytes not yet taken can still reach the gateway and the device. On a serial line (`rtu`) nothing is closed. On every framing, a side-effect read that times out after it was sent whole, or whose answer is broken, is logged as lost: its flags may be lost. A broken answer closes nothing for the side effect (`tcp` still closes for any broken frame); a gateway's "unit unreachable" is no loss. 11.3: the record `driver-side-effect-lost` (WARNING; CHANNEL, DEVICE, TABLE when the protocol names the space, FIRST, LAST, COUNT), under the per-device rate limit and the budget of 0.30; its kind's name in `driver-held-at-stop` is "side-effect lost", and with seventeen kinds every name still fits the 384-byte message (377 bytes at the stop, 379 at a reload). 2.2 and 2.3: `FrameProtocol::space_name`, a virtual with a default, the name of an address space as static storage, read once when the driver is built; Modbus names its four tables. Conformance test 14 covers both stream framings. **Migration:** an `rtu_over_tcp` channel now reconnects after a timed-out side-effect read; every unit behind the gateway sees the reconnect, with its values, state and identity kept (conformance test 36), and back-off bounds reconnects. Every framing logs `driver-side-effect-lost` for a timed-out or broken side-effect read, where it was silent before. A protocol built outside this repository that does not override `space_name` compiles unchanged, and its records leave TABLE out. No key, default, tag or `config_hash` changes. |
| 0.34 | 2026-12-22 | Ruled by the lead on 2026-12-22 (#502, the SCADA review of PR 501; D-327), an interim signal until the alarm service (#490). 10 and 11.3: the main thread asks whether `scada-tagd` is down (TD 10.1) at most once a second; while it is, the WARNING `driver-tagd-down` (FIRST_TIME_US, DOWN_S) at once and every 10 min, at most one per 10 min across episodes, and the NOTICE `driver-tagd-back` (FIRST_TIME_US, DOWN_S) when it is back, if a WARNING was logged; the status text starts with `scada-tagd down since <UTC time>; ` meanwhile, before the prefix of 0.32. 10: a load at the start or after a reattach that ends while `scada-tagd` is down is held until it is back, then applied, or dropped if a newer version became active; a live reload is applied, because the generation it runs in is unchanged. **Migration:** none for a protocol. Two new records, WARNING and NOTICE, at most one each per 10 min. A start or reattach load that ended while `scada-tagd` was down was dropped with `driver-load-dropped` REASON `not of the generation attached to` and loaded again after a new attach, as long as `scada-tagd` stayed down; it is now held and applied once `scada-tagd` is back, and `driver-load-dropped` names it only when a newer version replaced it (REASON `the active version moved while it was held`). A driver still never applies such a load while `scada-tagd` is down. No key, default, tag or `config_hash` changes. |
| 0.35 | 2026-12-23 | Approved by the product owner on 2026-12-23 (#509, option A; D-331), with TD 2.10. 2.5: `scada-io`'s scan thread calls `scada_tag_notify_wake` once per cycle, every cycle, after its last channel, in place of `scada_tag_notify`; the looks and the clock check it leaves out run on the main thread through `scada_tag_status` once a second; the open item of #116 point 3 is closed. 13.3: the row of `scada_tag_notify` becomes the futex wake of `scada_tag_notify_wake`. Migration: none for a protocol driver, whose channel workers keep `scada_tag_notify` after each delivery; `scada-io`'s scan thread changes its call, and a consumer of `io.scan`'s tags is woken within a scan period, not at its wait's 100 ms slice. |
| 0.36 | 2026-12-23 | Ruled by the product owner on 2026-12-23 (#518; https://github.com/Malekkz/MBox/issues/518#issuecomment-7991177591; D-344). 0.35 is #509's. 3.5: a local-channel row. A device of an open local channel whose HAL call fails (`read_inputs`; from 107-c2b `write_outputs`) is DEMOTED, its points BAD with COMM_FAIL, and RUNNING again after 10 OK `read_inputs` calls in a row; it skips INITIALISING. The scan publishes each change with a new epoch: the atomic first when the state gets worse, the tag first when it becomes RUNNING. 13.2 and 13.5: check 8 refuses requests to such a device with DEVICE_UNAVAILABLE; an order taken before the change is refused at its execution; an order already written keeps its own result; a `READ_NOW` to such a device is answered after the channel's next scan read: OK if it succeeds, TIMEOUT `NO_RESPONSE` if it fails (the read's outcome COMM_FAIL, 8.14); it sends no probe of its own, so 8.14's one probe per 10 s does not apply. 13.5, ruled by the committee on 2026-12-23 at the owner's delegation (https://github.com/Malekkz/MBox/issues/518#issuecomment-7999019499): a due fail-safe write is held only while the HAL calls fail and goes out in the cycle after the first OK call, while orders stay refused until RUNNING. 11.3: `io-device-demoted` (WARNING) and `io-device-recovered` (NOTICE), CHANNEL, DEVICE and EPISODES, per device and kind the first at once and then at most one summary per 10 s. 11.1, by the same ruling: what each signal means for a local channel, `period.<group>` the scan's achieved period over its last 10 completed `read_inputs` calls. **Migration:** none for a protocol driver. `scada-io` now publishes DEMOTED on a HAL failure where it kept RUNNING, so a request to such a device ends REJECTED DEVICE_UNAVAILABLE at check 8 where it was written by `write_outputs`; and it now writes the system tags of 11.1 for its channels and devices, `period.<group>` included, which read BAD NOT_INIT before (#518), with the local meanings 11.1 now gives. No key, default or `config_hash` changes. |
| 0.36 (erratum) | 2026-12-24 | Editorial, no version bump and no change of behaviour (#136, the lead's errata of 2026-12-24). 13.5, "A channel `open_channel` could not open": commands to it are refused at check 11, REJECTED `COMM_FAIL`, nothing sent, as a remote order whose connection is down, where the text said check 8, whose list does not name the `CONNECTING` its devices are published in (D-254, deviation A-3). 13.5 also says what 3.5 already decides for a disabled device of an enabled channel: the backend leaves its lines out, so they are not requested, read or written, and a write that names one is REFUSED (D-334). **Migration:** none. |
| 0.37 | 2026-12-24 | Ruled by the committee at the owner's delegation (#525, option B; https://github.com/Malekkz/MBox/issues/525#issuecomment-8025768498; D-346), with the lead's conditions on the plan. Of #525 and #528 (107-c2b), the first to merge takes 0.37 and the other the next, in merge order. 13.5: `HalStatus::GONE`, from `read_inputs` only, for a channel whose device went away after its open. A channel without outputs is ended: its points 5.2's ABSENT, its devices CONNECTING with a new epoch, its `state` 0, its requests refused COMM_FAIL at check 11, a held `READ_NOW` answered TIMEOUT `NO_RESPONSE`; it is handed back to the main thread with release and acquire, closed with no `set_safe_state`, and opened again as for ABSENT at its maximum back-off. The reopen starts each point's input state again, and the points stay ABSENT until its first read. A channel with outputs treats GONE as a FAILED call until #525's second part (D-351). 3.5: a local-channel row for CONNECTING while gone. 11.1: `points_absent` and `state` while gone. 11.3: `io-channel-open` STATE `gone` (WARNING) and its return STATE `open` WAS `gone` (NOTICE), with EPISODES, per channel and kind the first at once and then one summary per 10 s. **Migration:** a backend that never answers GONE is unaffected; one that does answers it from `read_inputs` only in this version. The `gpio` backend answers GONE for ENODEV on a read, where it answered FAILED. A local input channel whose chip is unplugged now reads 5.2's ABSENT with its devices CONNECTING, where it read COMM_FAIL with its devices DEMOTED, and is opened again when the chip is back, without a restart of `scada-io`; a consumer or an alarm keyed on COMM_FAIL sees ABSENT for such a chip. No key, default, tag or `config_hash` changes. |
| 0.38 | 2026-12-24 | Approved by the product owner on 2026-12-24 (#107, items C1 and C2 of the 107-f plan; https://github.com/Malekkz/MBox/issues/107#issuecomment-8039923491; D-359). 0.37 is #525's (D-346). 13.5: a new `Hal` call, `placement`, on the main thread after each OK `open_channel` and before the hand-over, makes no system call and allocates nothing; it returns `HalPlacement`: whether the channel's calls run on a helper thread, why (`PlacementReason`: `scan: every_cycle`, `scan: helper`, `iio`, `auto` on the platform bus, `auto` off it), and its call bound, the longest one HAL call may take on the channel, derived by the backend and greater than 0; the answer is fixed until the channel is opened again. 13.1: the placement decides the scan thread or a helper; the helper's stall bound is the call bound plus 1 s, where it was "its bus timeout" plus 1 s; a helper never writes a tag and takes no lock the scan takes; a helper stuck at an orderly stop, or at a reload or generation change that ends its channel, is waited for at most the call bound plus 1 s, then the process logs `io-helper-stuck` and ends with the stall's exit status, its PENDING rows journalled NOT_APPLIED, its channel not closed and its state never freed by another thread; the process finishes exiting only when the stuck call returns, and the stop step retries within its 5 s; a call bound is at most 5 s (`MAX_CALL_BOUND_NS`), and a channel whose derived bound is above it fails its open (FAILED, with a reason naming the bound and the cap), so the stop budget is fixed. 11.3 also gains `io-helper-realtime`, `io-helper-unnamed`, `io-channel-moved` and `io-slow-calls`. 13.1, the committee's ruling of 2026-12-24 under the owner's delegation (https://github.com/Malekkz/MBox/issues/107#issuecomment-8039975280): a helper with no result within the call bound plus 1 s is treated as failed calls (3.5, 0.36): its inputs BAD with COMM_FAIL, its devices DEMOTED with a new epoch (check 8 answers DEVICE_UNAVAILABLE), its fail-safe writes PENDING and not counted toward `failsafe_max_refusals`, an order in flight answered TIMEOUT `NO_RESPONSE` once (13.5); a late result is applied with its own times, and the devices are RUNNING after 10 OK reads; where 0.36 said its points went STALE and its channel's state rose. 13.4 and 13.5 cite it. 11.3: `io-channel-placement`, `io-helper-started` and `io-helper-stuck`. **Migration:** none for a protocol driver, a key, a default, a tag or a `config_hash`; no helper ran before, so the stall's new meaning changes no running tree. A backend whose derived call bound would be above 5 s fails that channel's open; no backend in the tree derives one. Every `Hal` backend implements `placement`: the test HAL and the simulator from the channel's `scan`, the `gpio` backend from the binding and the chip's bus that its open found, the `iio` backend (107-h) with `helper` true. The code follows in 107-f1a, which adds the call to `scada/driver/hal.h` and the backends; until then a channel that needs a helper is refused at its open, as before, so no tree behaves differently. |
| 0.39 | 2026-12-24 | Ruled by the product owner on 2026-12-24 (Q8 of 107-c2b; https://github.com/Malekkz/MBox/issues/107#issuecomment-8039923491; D-354). 13.4: the stop step reads the expanded file of the configuration `scada-io` last served, which `scada-io` records in its runtime directory before it opens any line under it and before a live reload applies anything of a new version; without a usable record, the file of the generation or of the active version, as before; a recorded configuration that cannot be loaded writes nothing. The step tries a held line and a blocked bus again within its 5 s, and exits with a failure status when no configuration could be loaded or an output could not be written. 11.3: `io-running-not-recorded` and `io-safe-running-unusable` (ERROR); SOURCE `running` of `io-safe-loaded`; `io-safe-write-failed` also for each output of a channel not served. **Migration:** none for a protocol driver, a key, a tag or a `config_hash`. The unit of `scada-io` needs a runtime directory, writable by `scada-io` and kept until its stop step has run, which runs as the same user (107-e2); without it `scada-io` opens no line. |
| 0.40 | 2026-12-24 | Ruled by the committee at the owner's delegation on 2026-12-24 (#136 batch 1, point c59; https://github.com/Malekkz/MBox/issues/136#issuecomment-8047669101; D-362, superseding D-150 in part). 0.37, 0.38 and 0.39 are #525 a's, #107 107-f0's and #107 107-c2b-2's. 8.2: checks 5 and 6 do not count LOCAL_TIME or TIME_UNCERTAIN as flags of the mode tag or the local-panel input: both describe the timestamp, not the value. The same holds where the same predicates run: O-2 (BAD with OWNER_DOWN and a stored AUTO), check 6 again before an AUTO order's first byte (R-21) and before each AUTO refresh (R-20), 8.12's mode test before a refresh ("as check 5"), the fail-safe's read of an AUTO mode while `scada-cmd` is down, and a live selection's end on a mode change (8.6). The rate's reference (D-150) still refuses a target that reads TIME_UNCERTAIN. **Migration:** a request whose mode tag or panel input reads GOOD with TIME_UNCERTAIN, and an AUTO request whose mode reads BAD with OWNER_DOWN and TIME_UNCERTAIN, are no longer refused at checks 5 and 6; an AUTO order or refresh is no longer stopped by such a panel input; a selection whose mode tag gains TIME_UNCERTAIN is no longer ended as a mode change. Every other flag still fails, alone or beside these two. No key, default, tag or `config_hash` changes. |
| 0.41 | 2026-12-25 | Ruled by the committee under the product owner's delegation (#136 batch 1, c69, https://github.com/Malekkz/MBox/issues/136#issuecomment-8047669101; #565, D-363). 17.1: **CF-646**, an output whose target has `invert: true` and an explicit write encoding, refused by the framework's compile, so at the start and in the check mode (stage 7). 8.5: a frame protocol fills an output's `on` and `off` lists only from an explicit encoding, a requirement the rule relies on. Until 0.41 such an output wrote the encoding as written and `invert` did not apply to its writes (D-185's interim). **Migration:** a tree with the combination, accepted before, is refused at stage 7 and at the start; give the encoding's patterns as the device needs them and drop `invert`, or drop the encoding. No other code, key or default changes. |
| 0.42 | 2026-12-25 | Ruled by the committee at the owner's delegation (#525: option B and its rule 1, https://github.com/Malekkz/MBox/issues/525#issuecomment-8025768498; and its answers on #525's second part, given to the lead on 2026-12-25 with the SCADA and systems reviewers' concurrence; D-351), #525's second part, its first step. 0.38 to 0.41 are #107 107-f0's, #107 107-c2b-2's and #136's. 13.5: GONE also from `write_outputs` and `set_safe_state`, and it ends any local channel, with or without outputs; on a channel served by a helper, GONE is a failed call until 107-f2 (D-359); the call that answers it is the channel's last. A write call that answers GONE sets its results per line request: OK for the requests that went before the failing one, whose orders keep their answers, NOT_WRITTEN for the rest; an order not written is answered REJECTED COMM_FAIL by a device already CONNECTING, and no order is written again after the reopen. Every point of a gone channel, its outputs' targets included, reads ABSENT while it is gone. A live selection on its outputs ends (D-184's epoch rule), and a refresh (8.12, phase 5) ends. The committee's rule 1: each APPLIED fail-safe row of a gone channel goes back to PENDING, journalled `level_unknown`, and its write goes at once when the channel is open again; a stop does not wait for a gone channel, whose PENDING rows are NOT_APPLIED. 8.13.3: the APPLIED to PENDING row. 13.4: an absent channel is final (as 0.39 has it) and now no failure: its outputs are not counted as not written and get no `io-safe-write-failed`. 11.3: `io-failsafe` EVENT `level_unknown` (WARNING); `io-safe-channel` STATE `absent` at WARNING (it was ERROR); `io-safe-done` CHANNELS_ABSENT, apart from CHANNELS_NOT_SERVED. The stop step's own retries of a FAILED open are 0.39's. 3.5: CONNECTING while gone for any local channel. The reopen still requests each output by its `at_start`; the committee's rule 2 is the next step of #525's second part. **Migration:** a backend may now answer GONE from `write_outputs` and `set_safe_state`, and must then set each result as above; one that never answers GONE is unaffected. `scada-io` serves no output yet (D-305, until 107-c2b-3), so no process writes differently until then. A consumer of the `io-failsafe` records sees the new EVENT `level_unknown`; a filter on `io-safe-channel` at ERROR no longer sees STATE `absent`, and `io-safe-done` gains CHANNELS_ABSENT. No key, default, tag or `config_hash` changes. |
| 0.43 | 2026-12-25 | Approved by the committee in its ruling on #557 (https://github.com/Malekkz/MBox/issues/557#issuecomment-8040248200; D-357). 0.42 is #525 B1's (PR 578). 11.3: `scada-io`'s start-up records of the memory lock, `io-memory-locked` (INFO) and `io-memory-lock-refused` (WARNING with ERRNO), emitted since #107 (D-312) but not listed until now, and the new WARNING `io-locked-pages-movable`, logged once after `io-memory-locked` when `vm.compact_unevictable_allowed` reads 1. **Migration:** the two memory-lock records keep their ids, levels and fields; a journal filter can now name them. `io-locked-pages-movable` is new: a unit whose kernel setting is 1 gets one more WARNING at each start of `scada-io` until the setting is 0 (installation guide, section 7). Nothing refuses to start. No key, default, tag or `config_hash` changes. |
| 0.44 | 2026-12-25 | Rulings for 107-c2b-3 (D-355): the product owner on #528 (https://github.com/Malekkz/MBox/issues/528#issuecomment-7995862693), the committee on its Q3 and Q5 (https://github.com/Malekkz/MBox/issues/528#issuecomment-8034381218), and on the lines at a generation change (2026-12-25). 8.13.1, 13.5: a local output no longer served ends once: the write, the journal, the release; with `hold` it is recorded as no longer controlled, also after a restart. 13.5: a generation change with local outputs; `AtStart::LEVEL` and `start_level`, which the framework alone sets. 12: a device with an output is disabled through the detach. 11.1: write calls count in a local device's `requests`, `errors` and `last_status` and in the channel's `requests_per_s`. 11.3: `io-output-uncontrolled`, `io-served-not-compared`, `io-generation-read`, `io-generation-unread`, EVENT `uncontrolled` of `io-failsafe`, COUNT of `io-failsafe-end-failed`. `scada-io` carries out the behaviour of its outputs from 107-c2b-3b on; until then it refuses them. **Migration:** a HAL backend must request an output with LEVEL at `start_level`; the simulator does. A protocol driver detaches where it disabled a device with an output live. No key, tag or `config_hash` changes. |
| 0.45 | 2026-12-25 | Ruled by the committee (SCADA and systems) at the owner's delegation on 2026-12-25 (#107, 107-f1b, its options A and S2 and the SCADA ruling on its Q1; D-359). 0.41 to 0.44 are #565's (D-363) and those of PRs 578, 582 and 587. 13.1: a helper's stall is measured per call, from the later of the request's post and the start of the helper's call in progress, where 0.38 said "no result within the call bound plus 1 s" from the post: one request may hold `set_safe_state`, `write_outputs` and `read_inputs` in turn, each within the bound. 11.3: `io-helper-stalled` (WARNING), rate-limited per channel as D-148's; the return is `io-device-recovered`'s. **Migration:** clarifies the stall's measure, and adds a WARNING record; no running behaviour changes, since helpers were not yet served by a running tree. No key, default, tag or `config_hash` changes. |
| 0.46 | 2026-12-25 | Ruled by the committee (SCADA and systems) at the owner's delegation on 2026-12-25 (#107, 107-f1b-2; the systems review of the f1b plan; D-359). 0.45 is 107-f1b-1's. 13.1: the wait for a helper at a stop or a channel end is per call, a call in progress given up on at its call bound plus 1 s from its start, under a cap of twice the call bound plus 1 s from the start of the wait (at most 11 s), where 0.38 said "at most its channel's call bound plus 1 s"; a helper asked to stop makes no `read_inputs`, only the writes the stop's rows need; one given up on makes no further call and publishes nothing, and the process ends without running destructors. 11.3: `io-helper-stuck` carries CHANNEL, CALL, CALL_BOUND_NS and WAITED_NS. **Migration:** `io-helper-stuck` loses BUS, which nothing could fill (no backend reports a bus; a bus name comes with 107-f3), and gains CALL_BOUND_NS and WAITED_NS; the stop budget's helper part grows from 6 s to 11 s at most, so the whole stop is about 17 s (D-359). No key, default, tag or `config_hash` changes. |
| 0.47 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 1, c44.T4 and c47.5, https://github.com/Malekkz/MBox/issues/136#issuecomment-8047669101; #565, D-367), with configuration schemas contract 0.36. 8.13.1: the local-output defaults `on_shutdown: safe` and `on_control_loss: { safe, after: 0s }` are for a `single`, `double` or `setpoint`; a `step`, `pulse` or `trigger` and a dangerous target default to `hold`, as CS 7.2 says. **Migration:** no behaviour changes; `scada-conf` writes these defaults into the expanded file, and has given these outputs `hold` since D-124. The former row read as `safe` for every local output. |
| 0.48 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 1, c8.1, https://github.com/Malekkz/MBox/issues/136#issuecomment-8047669101; #565, D-366). 7.4: what a probe reads. A probe never reads a `side_effect` or `exclusive` range: a device whose only probe was one whole poll cycle that read such a range (D-138's R8) is no longer probed. It stays `DEMOTED` or `REFUSING` until a reconnect after a lost connection, which now polls it again, or a restart; configuration schemas CW-609 names such a device. 8.14 now says what the code has done since D-183: a point that only a chain reads is refused `NOT_SUPPORTED`, so a device left without a probe has no `READ_NOW` either. **Migration:** a device whose every read is a `side_effect` or `exclusive` range (or that reads nothing) was probed by a whole poll cycle each back-off, so its flags were read and cleared once per back-off while it was demoted; it is now not read at all until a reconnect or a restart, and its points stay BAD with COMM_FAIL meanwhile. A site that needs such a device back without a reconnect adds a readable point outside every range (a probe) or an identity check. A reconnect after a lost connection now makes such a device `INITIALISING`, where it kept `DEMOTED`. No key, default, tag or `config_hash` changes. |
| 0.49 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 2, DI-R2, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-370). 3.6: an answered identity read empties the unit's failure count, makes no device `RUNNING` and resets no back-off (c34.4, D-147). 5.2: a value the device reports as forced stays room (c27). 5.5: only a companion that one of the point's rules reads makes the sample BAD (c12.3, D-131). 6.2: under overload groups are served by priority and a lower one can starve (c80, D-136, D-338); a probe past its floor goes ahead of step 3 (D-14, D-138). 7.1: the retry rule: a broken answer is retried on `rtu` and `rtu_over_tcp`, a probe, a `READ_NOW` and an exception answer never (D-12, D-140); the early verdict of a timed-out read (c12.1, D-140 J2). 7.2: a pseudo-terminal keeps no parity setting (c17.4, D-141). 7.3: a probe's answer neither empties the run nor resets the reconnect back-off (D-15, D-140); a device with its identity check pending is not eligible (c34.3, D-147 S8); with none eligible the run's length decides (D-10, D-139); a reconnect keeps counts and demotion (D-16, D-139); `TCP_USER_TIMEOUT` counts `timeout` and `write_timeout`, not `write_timeout_per_value`, and bounds unacknowledged data (c17.3, D-141). 7.4: one probe per unit; the probe back-off, its reset by an answered poll and its doubling after a probe's recovery (D-15, c12.5, D-147 G6); units recover independently (c8.5); the probe budget: window, floor and floor spacing (D-14, D-9, c12.6, D-138); a dead block of a live device rests (c8.6, D-140 G8). 7.6: `decreases` fires on a counter's wrap too (c36.1, D-147 M6). **Migration:** text aligned to existing behaviour; no behaviour change. No key, default, tag or `config_hash` changes. |
| 0.50 | 2026-12-26 | Ruled by the committee under the owner's delegation (#136 batch 2, D-17 option B, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591; D-372). 7.1: on `rtu_over_tcp`, once the first byte of an answer is in, the rest has the request's time-out (`timeout`, or the write's time-out with its per-value part) when that is longer than the frame time plus the margin; `tcp` and serial lines are unchanged. The stall limit (2.6) and the stop budget (CF-645) count the same wait. **Migration:** on `rtu_over_tcp` a long answer that a serial gateway forwards in pieces more than 20 ms apart, within the time-out, is now accepted. A read of it is GOOD where it was COMM_FAIL; a write's result is the device's answer where it was TIMEOUT `NO_RESPONSE` with the connection closed, which matters to command results. A request whose answer stops partway now waits up to its time-out after its first byte before it is broken, where it waited 20 ms: on `rtu_over_tcp` one request can take about twice its time-out, once for the first byte and once for the rest (with the default `timeout` of 1 s, about 2 s). Each write step of an `rtu_over_tcp` channel counts its write time-out a second time in the stop budget, so a channel whose budget was near CF-645's 62 s may now be refused, and CF-645's message then names the cause: lower `write_timeout` or split the channel. The stall limit grows the same way. No key, default, tag or `config_hash` changes. |
| 0.51 | 2026-12-26 | Ruled by the committee at the owner's delegation (#525: its rule 2, https://github.com/Malekkz/MBox/issues/525#issuecomment-8025768498; and its answers on #525's second part, given to the lead on 2026-12-25 with the SCADA and systems reviewers' concurrence; D-351), #525's second part, its second step; 0.43 to 0.50 are other changes'. 13.5: `OpenKind` and `opens_at_safe`; `open_channel` takes the kind. Every open after a GONE, until one succeeds, is a REOPEN: each output with a safe value is requested at it, whatever its `at_start`, and every other output as it is. At the take-over of a reopened state a FAILED row starts again as PENDING, its refusals reset, and a PENDING row whose action is the safe value the open set is APPLIED, journalled `reopen`, and not sent again; an output requested as it is reads BAD with NOT_INIT until its next OK write (no old level is shown), and no earlier order is written again. 8.13.3: the FAILED to PENDING and PENDING to APPLIED rows of a reopen. 11.3: `io-failsafe` EVENT `reopen` (NOTICE); `io-output-level-uncertain` (WARNING, CHANNEL, OUTPUT, EPISODES), limited as `io-device-demoted`. A REOPEN never uses 0.44's `at_start: LEVEL`, which is the open after a generation change: the device that came back replays nothing. At a generation change, a channel gone while its lines were held is opened as a REOPEN, and a channel opening at LEVEL whose open fails is retried as a REOPEN. The scan's take-over follows the open's kind as handed over, so every REOPEN journals its `reopen` records and counts its uncertain outputs. **Migration:** every backend's `open_channel` takes `OpenKind` and requests its outputs by `opens_at_safe(output, kind)` in place of `at_start` alone; at START this is what it did. The `gpio` backend runs no channel with an output yet: its REOPEN line request (the output flag and an output-values attribute, counted in the request's attribute slots) comes with its outputs, in the `gpio` write path's own pull request. `scada-io` serves no output yet (D-305), so no process writes differently until then. A consumer of the `io-failsafe` records sees the new EVENT `reopen`, and `io-output-level-uncertain` is new. No key, default, tag or `config_hash` changes. |
| 0.52 | 2026-12-26 | Ruled by the committee under the owner's delegation (#136 batch 2, c8.4 option A with the systems conditions, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591; D-375). 7.3: on `tcp`, while no unit id is eligible (every polled unit demoted, refusing or in MISMATCH), a probe that ends with no byte of an answer by its time-out adds one to the run of consecutive time-outs, so the connection is lost after `lost_after_timeouts` of them, and the reconnect follows the existing back-off. A probe's answer, with data or by a gateway's exception (0x0A, 0x0B), empties the run exactly when its time-out would have added to it, while no unit id is eligible, and then also counts as the connection's valid answer for the `reconnect` back-off. While some unit id is eligible a probe neither adds, nor empties, nor counts for the back-off, as before (D-140 R10, which D-375 amends in part). A probe cut short to its window, a broken answer, one not sent, and an operator's `READ_NOW` sent as a probe never count. 7.3's run paragraph keeps the revision DI-R2 made to it (0.49). The probe that loses the connection does not double its device's back-off (as D-139), so that device is probed again as soon as the new connection is up. `rtu_over_tcp` and serial lines have no run and are unchanged. **Migration:** a `tcp` channel whose every unit is demoted, behind a gateway that accepts the connection and forwards nothing, is now closed and reconnected after `lost_after_timeouts` probe time-outs (with one unit and the defaults of 3 and 10 s, about 70 s after its demotion, the probes 10 s, 20 s and 40 s apart; sooner with several units), where only a peer close or `TCP_USER_TIMEOUT` reconnected it; the devices stay DEMOTED across it (7.4), and with #136 batch 1's c8.1 a reconnect also polls a probeless device again. A gateway that drops its session now and then while every device is demoted, answering a probe in each session, is reconnected at the `reconnect` minimum each time, where it climbed to the maximum. A channel with any unit still polled, and one whose gateway answers the probes and keeps its session, are unchanged. No key, default, tag or `config_hash` changes. |
| 0.53 | 2026-12-27 | Ruled by the committee at the owner's delegation on 2026-12-25 (#136 batch 2, c32, option A; #591; D-376). 5.1: a VALUE sample whose kind is not its point's raw type is a protocol fault: BAD with OUT_OF_RANGE, the value kept, never converted by its own kind, with the receive time and LOCAL_TIME, and counted in `sys.dev.<device>.invalid`; only the kind is compared, not the width. 11.3: `driver-sample-kind` (WARNING; CHANNEL, DEVICE, POINT, KIND, RAW_TYPE; once per device) and `scada-io`'s `io-sample-kind` (the same fields, once per device, from the main thread); the stop record's eighteenth kind name, "wrong sample kind", does not fit with all the others, so with every kind held the last two names are counted. Conformance test 5's vectors name each point's raw type (`raw_type=`) and fix the refusal. **Migration:** a protocol that delivered a sample of another kind than the point's raw type, which was converted by the sample's own kind, now has that point BAD with OUT_OF_RANGE and one WARNING record per device. Neither in-tree protocol, the Modbus driver or `scada-io`'s backends, does: Modbus decodes each point to its raw type (its decode fuzz target checks it), and the backends deliver a bool for a digital point and a float for an analog one. A protocol built outside this repository must deliver each VALUE in its point's raw type. No key, default, tag or `config_hash` changes. |
| 0.54 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 2, D-8 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-383). 6.5 states E1 of D-135: the keep-alive request is the shortest planned request outside every `side_effect`, `exclusive` and `no_read` range and every chain, never a chained one; else a request of its own from a whole chain part with no side effect; else none. 17.1: CW-641, the framework's warning for an enabled device with `keepalive` on and no keep-alive request. Migration: none; a tree that compiled before compiles the same, with a new warning for such a device. |
| 0.55 | 2026-12-27 | The committee's rulings on the plan of #107 107-d2, under the owner's delegation (D-404). **Review by a person: fail-safe output behaviour, restart behaviour.** 13.5: the hand-over of a channel's lines at a generation change and at every reload of `scada-io`: `classify_change` (SAME, RECONFIGURE or REPLACE per line, and the old point on the same physical line) and `reconfigure_channel` (in place; on FAILED the state is good only for `close_channel`); the handed state taken over with nothing written; the fallback to a close and a REOPEN; one line request per output line; what glitch-free means. 12: a reload of `scada-io` is live by the hand-over, its fail-safe rows carried. 13.4: the reload no longer moves every output. 11.3: `io-output-reconfigured`, `io-channel-handover-failed`. **Migration:** every `Hal` backend implements `classify_change` and `reconfigure_channel`; a backend that cannot reconfigure answers FAILED, which takes the fallback. A consumer of `io-failsafe` records sees no record for a line kept by a hand-over, and an `io-failsafe` record of the carried row only where its value changed. |
| 0.56 | 2026-12-27 | Ruled by the committee (SCADA, with systems on the journal) on #640 and its plan (D-399), on what 0.51 added. Every output that a REOPEN requests at its safe value has one `io-failsafe` EVENT `reopen` record, whatever its row's state; 0.51 wrote it only for a row PENDING at that value, so an output in normal control, and every output after a generation change, moved with no record of its own. 8.13.3: the row for every other state. 11.3: FROM and TO of `reopen`, its bound (no rate limit), the journal's size (at least 64 records and four for each output) and the drain, which takes only what the log queue has room for; and that a drop on queue `main` at a stop or a channel end may include `io-failsafe` records, so that an absent one then proves nothing. 13.5: the same in the reopen's bullets. **Migration:** a consumer of the `io-failsafe` records sees EVENT `reopen` also with FROM and TO `none` (CONDITION `none`), for an output in normal control or after a generation change, and with FROM and TO `pending`, for a `release` still due or an output that ends. One that read `reopen` as "a fail-safe action was taken" must test that TO is `applied`. The text of the record changed. What an output does is unchanged. No key, default, tag, layout or `config_hash` changes. |
| 0.57 | 2026-12-28 | #107 107-h1 (D-403; the SCADA reviewer's rulings on the 107-h1 plan, relayed by the lead on 2026-12-27). 13.5: the `iio` backend, analog inputs read one value at a time from the system file system's IIO bus: its device found by its `name`, one `_raw` attribute held open per point, its outcomes at the open (ABSENT, or FAILED, with a channel that has only `_input` FAILED, "channel {c} has no `_raw` (only `_input`); not supported"), its placement (a helper, `IIO`, a fixed call bound of 1 s, with no key), and its read (GONE on ENODEV, FAILED on any other error, DEVICE_INVALID for a value that is not one). 11.3: `io-iio-channel-not-opened` (WARNING; CHANNEL, REASON, POINTS). **Migration:** an `iio` channel was compiled and not run (11.3, `driver-channel-not-run`); it is now opened and read on a helper, and its points take values where they were BAD with NOT_INIT. A tree whose `iio` device or channel is not on the unit sees its channel ABSENT, with the new record, in place of not run. `filter` and `clamp` are not applied, and configuration schemas 0.58 refuses a tree that sets them (CF-670, D-405) until 107-h3 applies them. No key, default, tag or `config_hash` changes. |
| 0.58 | 2026-12-28 | The reviews of PR 655 (#107 107-d2b; D-404). **Review by a person: fail-safe output behaviour.** 13.5: the line identity `classify_change` compares includes the direction, the `bias` of an output line as well as of a feedback input (an output's pull defines "off" where the line is open-drain or keeps its bias in output mode), and any drive-mode key if one is added. **Migration:** a stricter classification only: a line that 0.55 called RECONFIGURE for its `bias` may now be REPLACE; no line moves the other way, and no call or type changes. |
| 0.59 | 2026-12-28 | SCADA's ruling on 107-d2c (D-404). **Review by a person: fail-safe output behaviour.** 13.5: a HANDED take-over keeps each output's target value, quality and flags exactly as they were; nothing is written or journalled. **Migration:** wording only: 0.55's "UNCERTAIN only where the result of its last write was not known" said the same less exactly; no behaviour changes. Also the SCADA review of PR 663: 8.13.1 and 11.3 add EVENT `replaced` (NOTICE), one record at a HANDED take-over for each new or REPLACE output whose `at_start` set its line to its safe value, as 0.55's 13.5 promised ("both journalled"). **Migration:** a journal reader accepts the new EVENT value; no other record changes. And the C++ review of PR 663: `Hal::reconfigures(channel)`, and 11.3's `io-channel-reopened` (NOTICE): a hand-over of a channel whose backend does not reconfigure (`gpio` and `iio` until 107-g3) closes it and opens it as a REOPEN with no WARNING; a FAILED from a backend that reconfigures stays the fallback's WARNING. **Migration:** every `Hal` backend implements `reconfigures`; a journal or log reader accepts the new EVENT value and message. |
| 0.60 | 2026-12-28 | #107, 107-f2a: the plan approved by the lead with its blocker and two conditions (D-406), under D-359's slices and the committee's rulings on #525 (D-351). 13.5: GONE ends a channel served by a helper as it ends one on the scan thread, where it was a FAILED call. The helper makes no further call in the request after the call that answered GONE (a write call not made reads as NOT_WRITTEN), lets the state go, then publishes its answer; the scan takes it, ends the channel and hands the state back; a late GONE after a stall ends it too; a helper given up on does neither. A GONE the scan never took because it was joined first (a generation change) is taken by the main thread before any line is held: the channel is held gone, closed with no call, and reopened as a REOPEN, never at LEVEL. A channel ended as gone and not yet taken back at a generation change, on the scan thread or a helper, is held gone and opened as a REOPEN; before, it was not held, and the next configuration opened it at START with its own `at_start`. A fail-safe row's attempt moves at `level_unknown` and at a reopen's APPLIED too, each still with its one record, so a helper's answer to a write sent before is late (LATE_WRITE). 13.1: a late result with a GONE ends the channel. **Migration:** no backend changes: a backend already answers GONE as 0.42 has it. A helper channel whose device goes away now reads 5.2's ABSENT with its devices CONNECTING, closed and opened again as ABSENT, where it read COMM_FAIL with its devices DEMOTED; a consumer keyed on COMM_FAIL for such a channel sees ABSENT. `scada-io` places no channel on a helper on real hardware until 107-f3, so no process behaves differently until then. No key, default, tag or `config_hash` changes. |
| 0.61 | 2026-12-28 | Ruled by the committee on the plan of #107 107-g3, its question Q1, under the owner's delegation (D-411). **Review by a person: fail-safe output behaviour.** 13.5: the framework keeps each write's result of a `write_outputs` or `set_safe_state` call that answers FAILED, as it does for GONE since 0.42, so that an order whose line took its value is not answered as not sent. **Migration:** a FAILED call's per-line results are now kept; before, all were NOT_WRITTEN. A backend that answers FAILED must set each result as its line has it, or leave it as given (NOT_WRITTEN). An order of such a call may be answered OK, DEVICE_ERROR `DEVICE_FAULT` or TIMEOUT `NO_RESPONSE` where it was REJECTED `COMM_FAIL`, and a fail-safe output may be APPLIED, or count a refusal. The device is DEMOTED as before. No key, default, tag, layout or `config_hash` changes. |
| 0.62 | 2026-12-28 | #107, 107-f2b-1: the committee's ruling on the 107-f2b plan (D-410), under D-359's slices. 13.1: the slow-call window stated: every slow call counts, of any of the three calls on a scan-thread channel; the rule holds when the oldest of the last 3 is within 1,000 cycles of the newest; a test may arm it without `SCHED_FIFO`, the scheduling unchanged. 11.3: `io-slow-calls` counts the scan thread's calls only, never a helper's, and gains MAX_US, the slowest call it stands for; until the move is built it is logged for a channel whose rule is armed too, so that a unit under `SCHED_FIFO` is never silent; new `io-realtime-assumed` (WARNING), a test's only. The move itself is 107-f2b-2's. **Migration:** none for a backend. `scada-io` now logs `io-slow-calls` (DI 0.38 named it; no build logged it before): a channel whose HAL calls on the scan thread take over 1 ms under the normal scheduler, or with `scan: every_cycle`, now writes a WARNING, at most two per 10 s per channel, and so does one under `SCHED_FIFO` until the move is built. A helper channel never does. No key, default, tag or `config_hash` changes. |
| 0.63 | 2026-12-28 | Ruled by the committee (C++ and SCADA) on the plan of #107 107-g3c, under the owner's delegation (D-404). **Review by a person: fail-safe output behaviour, restart behaviour.** 13.5: a new `Hal` call, `release_lines`, and `reconfigure_channel` after it: a hand-over releases the lines given up on every channel, and closes every channel that is not handed over, before any line is requested. Before, each channel released and requested in turn, so a line that moved between two channels met its old holder (EBUSY) and its new channel took the fallback, which moved every output of it that has a safe value. **Migration:** every `Hal` backend implements `release_lines`: it moves there the checks, the allocations and the releases of its `reconfigure_channel`, which answers FAILED without it. `reconfigures(channel)` becomes `reconfigures(old, next)`, true only where one backend that reconfigures serves both: asked of each version alone, it could not tell a channel whose backend changed under the same name once two backends reconfigure. REASON of `io-channel-handover-failed` names the call that failed. A line given up has no holder while the other channels release theirs. No key, default, tag, layout or `config_hash` changes. |
| 0.64 | 2026-12-28 | Ruled by the committee on the plan of #107 107-g3, its questions Q2 and Q3, under the owner's delegation (D-411). **Review by a person: fail-safe output behaviour, shutdown and restart behaviour.** 13.5: a new `Hal` call, `found_levels`, and `LineLevel`: the level that an open found on an output it requested as it was, shown as the output's target UNCERTAIN with LOCAL_TIME, at a START as after a REOPEN. 11.3: LEVEL of `io-output-level-uncertain`, still a REOPEN's alone. 13.4 and 13.5: `AtStart::NOT_REQUESTED`: the stop step requests only the lines it writes. **Migration:** every `Hal` backend implements `found_levels` (all NOT_KNOWN if it cannot read a line back) and leaves out the line of an output that is NOT_REQUESTED. An output with `at_start: hold`, and one with no safe value after a REOPEN, reads UNCERTAIN with the level found where it read BAD with NOT_INIT until its first write. The LEVEL of `io-output-uncontrolled` may be a level found. A line whose output has `on_shutdown: hold` keeps its direction after a crash; before, the stop step made it an output. No key, default, tag, layout or `config_hash` changes. |
| 0.65 | 2026-12-28 | #107 107-g3c-2 (D-411; the committee's rulings on the 107-g3 and 107-g3c plans). **Review by a person: fail-safe output behaviour, restart behaviour.** 13.5: the `gpio` backend hands its lines over: a SAME output stays in its line request, and a line request of inputs is kept whole or made again whole. 11.3: `io-channel-reopened` is no longer for it. **Migration:** no call or type changes. A `gpio` channel of inputs is no longer closed and opened at a generation change or a reload: it logs no `io-channel-reopened`, and an input request with no change keeps its kernel debounce. No key, default, tag, layout or `config_hash` changes. |
| 0.66 | 2026-12-29 | #107 107-h3, part 1 (D-412; the SCADA and C++ reviews of the 107-h3 plan, relayed by the lead on 2026-12-28). **Review by a person: the conditioned value feeds interlocks and fail-safe conditions through other points' rules (5.5).** 5.1 step 4 gains the analog rule: after the scale, the FLOAT64 value is clamped to `[min, max]` (UNCERTAIN with OUT_OF_RANGE while the current sample is clamped), then filtered by a first-order backward-Euler filter of time constant τ, seeded by the first valid sample and again after a BAD one (a held value turned BAD past `max_age` included, by the next answer or the boundary check), left by a held value, started again at a reopen and with each generation; a non-finite output is BAD with OVERFLOW. Only a local protocol's `configure` sets the rule. 13.5: the `iio` read says the framework applies `filter` and `clamp`, and validation refuses them until `io` sets the rule. Conformance test 5 gains its vectors. **Migration:** none: no protocol sets the rule in this version, so every point is processed as before; `io` sets it in part 2 (configuration schemas, CF-670 withdrawn). No key, tag or `config_hash` changes. |
| 0.67 | 2026-12-29 | #107 107-g3d-1 (D-411; the committee's rulings on the 107-g3d plan, under the owner's delegation). **Review by a person: fail-safe output behaviour, shutdown behaviour.** 13.1 and 13.5: a helper thread serves no output: a `gpio` channel that serves an output and needs a helper is FAILED at its open, and at the first half of a hand-over, before any line is requested or released. 11.3: `io-outputs-not-served` stated, which D-305 and D-355 brought, now also from the open, once per reason. 13.4: the step opens a channel only if it has something to write; an inputs-only channel is no longer opened by the stop step, so it no longer appears in CHANNELS_ABSENT; scada-io reports absent channels at run time. **Migration:** none for a backend. No build serves a `gpio` output yet, so no channel that ran is refused. The step's CHANNELS_ABSENT, CHANNELS_NOT_SERVED and `io-safe-channel` no longer count or name a channel with nothing to write, and such a channel no longer fails the step. No key, default, tag, layout or `config_hash` changes. |
| 0.68 | 2026-12-30 | Ruled by the committee (systems) at the owner's delegation on 2026-12-27 (#107, 107-f3, Q1 of its plan; D-407). 13.5: `HalPlacement` gains `bus` (`PlacementBus`: `none`, `platform`, `i2c`, `spi`, `usb`, `other`, `unknown`), the bus the open found; where the open cannot read what a call bound derives from (a GPIO chip off the platform bus), the bound is the cap, and a backend reports a smaller one only once it is known never to fall below what the kernel can take. 13.1 says the same. 11.3: `io-channel-placement` gains BUS, the field DI 0.46 deferred to 107-f3. **Migration:** a backend that sets no `bus` reports `none` (the default), so the simulator and the test HAL are unchanged; a tool that reads `io-channel-placement` sees one more field. The `gpio` backend now opens a channel of inputs only on a chip off the platform bus, or with `scan: helper`, on a helper thread with a call bound of 5 s, where it refused it; a tree with such a channel that failed to open now runs it. A channel that serves an output and needs a helper is still FAILED (0.67). At a hand-over, the placement is `next`'s from the second half on (13.5). No key, default, tag or `config_hash` changes. |
| 0.69 | 2026-12-30 | #107, 107-f2b-2: the move of the committee's ruling on the 107-f2b plan (D-410, Q2 and Q3), under D-359's slices. **Review by a person: fail-safe output behaviour, command handling.** 13.1: the move stated. At the end of the cycle the rule holds in the scan thread makes no further call on the channel; the main thread gives the state to the channel's helper at its next poll, at most one heartbeat period later (100 ms by default), a stop's and a channel end's included; the scan takes the channel up there at its next cycle, with no reopen or take-over: the devices keep their state and epoch, and `sys.drv.<channel>.state` stays 1. While it moves, the inputs are not read, orders and READ_NOWs wait and each ends at its own expiry, and the fail-safe rows are evaluated every cycle, a write due going at the helper's first exchange, journalled once. A moved channel is placed on a helper at every later open until `scada-io` restarts, a reload's and a generation change's included, whatever `placement` answers; with no helper thread it stays on the scan thread until the next generation (a reload, a generation change or a restart), which retries the move. 11.3: `io-slow-calls` is no longer logged for a channel whose rule is armed: its slow calls are the window's, and its move is `io-channel-moved`'s (SCADA's interim record of 0.62 ends); `io-channel-placement` WHY `moved`, and its WARNING when no helper could be had, WHY `move_failed` and REASON `out of memory` or `thread creation failed`; `io-channel-moved`'s SLOW_CALLS and CYCLES stated, logged once per move by the main thread after the helper's `io-helper-started`, THREAD `none` when the generation ended first, the next generation's `io-helper-started` naming the thread. **Migration:** none for a backend, a key, a default, a tag or a `config_hash`. Under `SCHED_FIFO`, a channel placed on the scan thread by `auto` whose HAL calls take over 1 ms 3 times within 1,000 cycles now runs on a helper until `scada-io` restarts, its orders and fail-safe writes one helper exchange later, and `io-channel-moved` is logged; before, it stayed on the scan thread, counted only. An explicit `every_cycle` and the normal scheduler are unchanged. **The outputs guard (D-411; the committee's ruling on g3d's Q2):** 13.1 and 11.3: a channel that serves an output is never moved, under `SCHED_FIFO` included; its slow calls stay `io-slow-calls`', and the held rule is logged once per channel and generation as the new `io-slow-call-move-refused` (NOTICE, REASON `outputs`). The predicate is the framework's one `serves_outputs` (an enabled, run channel with an enabled device that has an output). **Migration:** a channel with outputs behaves as before 0.69; a log reader accepts the new message. |
| 0.70 | 2026-12-30 | #107 107-d2d-2, SCADA's ruling on the hand-over record (D-404). 11.3: `io-channel-open`'s WAS takes `handed`, for a channel taken over by a hand-over (13.5) at a reload in place or a generation change; nothing was opened on the hardware. **Migration:** a consumer that counts real opens of a channel leaves out the records with WAS `handed`; before this version such a take-over logged WAS `not tried`. |
| 0.71 | 2026-12-31 | Ruled by the committee under the product owner's delegation (#136 batch 2, D-6 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-384), with the C++ reviewer's conditions on the lead's plan. 2.2: `plan` gives OUT_OF_RANGE only for points that cannot be read within the request limits, as `plan_blocks` gives it, and `plan_refusal_code()` (default 641) names the protocol's code for that refusal, used when it is 650 to 699. 6.6: the planning of side effects (one request per range's points; a chain reads at most one side effect). 17.1: a refused plan is CF-641 except that case. **Migration:** a protocol that passes `plan_blocks`' status on changes nothing unless it overrides `plan_refusal_code`; one that returns OUT_OF_RANGE from `plan` for anything else must use another code. The Modbus driver now gives CF-650 for an oversized side-effect span and a two-side-effect chain, where it gave CF-641; the trees refused stay refused. |
| 0.72 | 2026-12-31 | SCADA's ruling on #688 (D-404), under the owner's delegation. **Review by a person: fail-safe output behaviour, control authority.** 8.13.2, rule 3: the attach grace is measured from the writer's attach, with the value of the configuration in force, so a live reload (12; 0.55) neither starts it again nor ends it; a new `control_attach_grace` shorter than the time since the attach ends it at once. The text said nothing of a reload, and `scada-io` ended the grace at each one. No key, tag or layout changes. **Migration:** none |
| 0.73 | 2026-12-26 | Ruled by the committee (SCADA) on the plan of #612 (https://github.com/Malekkz/MBox/issues/612#issuecomment-8092968852; D-380), with configuration schemas contract 0.63. 8.13.2, rule 3: the grace of an output also ends at the first AUTO request accepted for it in the generation. Before, an output moved by a `scada-control` that started and died between two looks of the writer at its region (one a second) kept that level for up to `control_attach_grace`. The superseding's hold still applies, and an output that no AUTO request moved keeps the full grace. Test 37. **Migration:** no key, default, tag or `config_hash` changes. An output in AUTO whose controller is not read up takes its `on_control_loss` action once the hold of its last AUTO request has passed (the longer of `after` and the owner's `heartbeat_timeout_ms`), where it waited for the grace. |
| 0.74 | 2026-12-31 | #107 107-g3d-2 (D-411; the committee's rulings on the 107-g3d plan, under the owner's delegation), with configuration schemas contract 0.64. **Review by a person: fail-safe output behaviour, shutdown and restart behaviour, command handling.** 13.5: the `gpio` backend serves outputs; the sentence that it serves none until 107-g3's last slice goes. 11.3: `io-outputs-bus-may-stall` (WARNING), a channel with outputs on the scan thread whose chip is off the platform bus. No call, layout or tag changes. **Migration:** none for a backend. A tree active before with a `gpio` output starts to drive its lines: see configuration schemas contract 0.64 |
| 0.75 | 2027-01-01 | Ruled by the committee on the 107-e2b design (#107; D-415): SCADA and C++, through the lead. **Review by a person: the start and reload refusals.** 13.5: `Hal::admit(running, next)`, main thread, where a loaded version is first handled (the start, a generation change after G3's read, a live reload), before any plan, build, end, pause or hand-over; the default admits. Not admitted: the first version ends the run with a new exit status, EXIT_LIMIT (5; 3 stays the test support's); a later one is refused as a reload is, or at a generation change cannot be used (G3: every output takes its `on_shutdown`, the process stays up and waits for the next version, the running record keeps the last served). 11.3: `io-files-short`, `io-files-not-raised`, `io-files-not-estimated`, `io-memory-lock-near-limit`, and `io-generation-unread`'s REASON `refused`. **Migration:** none for a tree, a key, a default, a tag or a `config_hash`; every `Hal` implementation inherits the default `admit`. A `scada-io` whose first configuration needs more descriptors than its limit, which ran before, now ends with 5 and is not restarted by its unit (RestartPreventExitStatus=5). |
| 0.76 | 2027-01-01 | Ruled by the committee under the product owner's delegation on #675 (https://github.com/Malekkz/MBox/issues/675#issuecomment-8261139338; SCADA, C++ and Linux systems, with conditions; D-416). **Review by a person: shutdown behaviour.** 13.5: `HalStatus::REFUSED` (5), appended: the configuration asks of this unit what its backend cannot serve, so no retry can help until the configuration or the unit changes. From `open_channel` and `release_lines` only; a cycle call that answers it is taken as FAILED (`cycle_status`). The run-time open retries it at the maximum back-off, as ABSENT, logged once at ERROR with its remedy. The `gpio` backend answers it for a channel that is not one of its own, a chip label of 32 bytes or more, a kernel with no GPIO, a kernel whose chips all lack the character device, no version 2 interface (ENOTTY, or EINVAL from the line-info probe), and an output that needs a helper; it stays FAILED for EBUSY, EPERM, EACCES, a line request's EINVAL, chips of which only some lack the character device, and a bus not known because a read failed; ABSENT as before. 13.4: the stop step never retries a REFUSED open: such a channel fails the step at once, with `io-safe-write-failed` for each output it would have written, instead of after the whole 5 s bound (D-411's cost). 11.1: `last_status`'s numbers. 11.3: `io-channel-open` STATE `refused` (ERROR); `io-safe-channel` STATE `refused`; `io-safe-done` CHANNELS_REFUSED; `io-outputs-not-served` REMEDY. **Migration:** a backend outside the tree that answers FAILED for a refusal by configuration may answer REFUSED, or keep FAILED and its retries; code that switches on `HalStatus` handles the new value. A journal reader sees `refused` where it saw `failed` for these causes; the stop step's record gains CHANNELS_REFUSED. A unit whose configuration names an output its chip cannot serve now stops 5 s sooner; its step still fails. No key, default, tag, layout or `config_hash` changes. |
| 0.77 | 2027-01-01 | Ruled by the committee under the product owner's delegation (#136 batch 2, C-10 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-385), with configuration schemas contract 0.66 and the SCADA reviewer's ruling on its limits. 6.6: a list of n writes holds its unit for (n − 1) write intervals; the compile warns when that exceeds the unit's shortest poll period or its devices' `idle_timeout` or `keepalive`. 17.1: **CW-642**. **Migration:** none; a tree with such a list gets one more warning, which blocks nothing. |
| 0.78 | 2027-01-01 | Ruled by the committee under the product owner's delegation (#136 batch 2, c76.1 and c76.2, option A each; https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-386). 7.3: a side-effect read also loses its flags when a gateway answers that it forwarded the request and the unit did not answer (`TARGET_SILENT`), and when the connection or port closes after `write` took the whole request; each is logged once in `driver-side-effect-lost`. A close after a send taken in part is no loss, and a gateway's `UNREACHABLE` stays no loss. 2.2's `TARGET_SILENT`, 11.3's record, conformance test 14 and annex A say so. **Migration:** `driver-side-effect-lost` now also appears for these two cases, where it was silent before; nothing else changes: no close, retry, demotion, quality or value. No key, default, tag or `config_hash` changes. |
| 0.79 | 2027-01-01 | Ruled by the committee under the product owner's delegation (#136 batch 2, c31, option B; https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-389). 11.1: counters, `last_ok_time` and averages (`response_ms`, `period.<group>`, `requests_per_s`) are written at most once every 10 s, not once a second; states, `last_status` and `points_absent` as they change, `requests_per_scan` with them; `last_ok_time` can lag up to 10 s, and nothing depends on it at a finer grain. The same for a local channel's tags written by `io.scan` (13). Test 34 says so. **Migration:** a reader of a device's or channel's counters, `last_ok_time` or averages sees them up to 10 s late, not 1 s; `last_status` and `points_absent` now arrive with the change, not up to 1 s later. The values at the stop are unchanged. The per-process tags are unchanged. No key, default, tag or `config_hash` changes. |
| 0.80 | 2027-01-02 | Ruled by the committee under the product owner's delegation (#705, fix A with C++'s conditions A1 to A7, https://github.com/Malekkz/MBox/issues/705#issuecomment-8292488278; D-420). **Review by a person: command handling; shutdown and restart behaviour.** 13.5: at a reload's end or a stop, the orders waiting behind a helper's exchange are refused ABORTED `NOT_STARTED`; those in the exchange are answered by its result, or as at a stall when the end's bound passes. Before, a READ_NOW in a helper's exchange at a live reload was never answered. **Migration:** none for a key, a default, a tag or a `config_hash`; only codes that exist. A requester that posted a READ_NOW to a helper channel just before a reload now gets its answer (OK, or ABORTED `NOT_STARTED` if it waited behind the exchange, or TIMEOUT `NO_RESPONSE` if the exchange outlived the end's bound) instead of none. |
| 0.4 | 2026-11-23 | Third pass of the committee on 0.3. The fail-safe state machine (8.13.1 to 8.13.5): the definition of control lost with its grace (`control_attach_grace`), what ends a condition (a mode change, an accepted request, control back), states and `<output>.failsafe`, a writer restart, which checks of 8.2 a fail-safe write passes, repeats with back-off, refusals and budgets (`failsafe_max_refusals`), the journal; removed outputs and slow writers at a generation change (O-18); tests 37 and 38 row by row. The run of consecutive timeouts as one determinate rule (7.3); a reconnect within `connect_timeout`; `TCP_USER_TIMEOUT` from the loss rule; a broken frame on `tcp` closes; a wrong unit id on `rtu_over_tcp` is dropped. `DecodeResult` with read-side kinds; the transaction id in a per-attempt record; run-time objects in the object table. Check 8 refuses a device before its identity check. Inverse scaling cites CS 7.2. Rulings R-18, O-18 to O-20; consequences of R-11, R-16, R-17. Tests 40 to 43. Migration: none |
| 0.3 | 2026-11-23 | Delta check of 0.2 by the committee. Consecutive timeouts close a connection only when they span every live unit; a close the driver makes itself keeps tags and states; `rtu_over_tcp` read timeouts do not close; a side-effect read timeout closes (7.3, R-15). Two-stage timeout with a margin of 3.5 characters or 20 ms (7.1). Transaction ids per connection; `EncodeResult`, `FrameState`, `DecodeResult` defined; IEC 104 and DNP3 stated as room (2.2). Outcome-queue admission rule (2.4). Stall rule: waits capped, connect counted (2.6). Run-time state kept across a reload (3.2, 12). Non-finite values BAD with OUT_OF_RANGE; `keep_last` UNCERTAIN and STALE then BAD; health point as CS (5). Command kinds with target types and safe actions; master-timed pulses refused (8.3, O-16). Exact integer conversion (8.4). Local-panel input for `local_blocks_auto` (8.2, R-16). Fail-safe actions repeated until confirmed, `<output>.failsafe`; warning for remote switching outputs left at `hold` (8.13, R-11, O-12). `READ_NOW` as a probe on a demoted device (8.14, R-12). Apply as CS 13; a driver without a channel idles (10). A logger thread writes the journal (11.3). Local I/O: helper channels by bus, AO reserved, `hold` keeps direction, the stop step's scope and what it promises (13). Tests 35 to 39; the #108 composition is CS's. One ruling id across both contracts (18). Migration: none; no code depends on 0.2 |
| 0.2 | 2026-11-22 | Committee review of 0.1 (C++, SCADA and Linux reviewers). The protocol interface is one request per call, the framework owns the exchange (2.2, D-93). Keys, defaults and codes are CS's; this contract cites them. Real-time tier in phase 2 is `scada-io` only; the `SCADA_RT` check stated as it is; allocation and system-call tests (2.5). Request queues per process and source, as reference 5.1. Watchdog ends the process (2.6). Reload builds aside and swaps (3.2). Raw pattern after byte and word order; non-finite values; exponent and integer arithmetic; counters (5). Side effects on register ranges (6.6). Timeout defined, frame time, serial lines, TCP rules: abortive close on a write timeout, consecutive timeouts, idle close, back-off, literal addresses (7). Command kinds, value conversion, selection on mode change, DIRECT on a selected output, `local_blocks_auto`, demoted devices refused, results retried, rate count at the first byte, refresh setpoint only and visible, one fail-safe table, fail-safe without waiting for audit (8). Process start and stop (10). Logging (11.3). Local I/O (13). Simulators and conformance tests extended; a composition for #108 (14, 15). Replayed events deferred (5.9). Decisions D-82 to D-99. Migration: none; no code depends on 0.1 |

## Annex A. Modbus (phase 2)

The protocol-specific rules of the Modbus driver (#105, #106), as far as
behaviour depends on them. The keys and their schema are CS annex A.

**Addresses.** Explicit table and register, `address_base` per template, no
hidden "4xxxx" arithmetic; 0 to 65,535. Unit ids 0 to 255 on TCP, 1 to 247
on RTU and `rtu_over_tcp` (0.24), whose frames reach a serial bus; unit 0 on
TCP is a normal unit. Broadcast is not used.

**Functions (X-17).** Reference 6.4's "function codes 1 to 6, 15, 16" is the
set the driver supports, not a set every device has. A device's or
template's function list and the substitutions it allows are CS's; the
driver never uses a function the device excludes.

**Frame checks** (`frame_state`, `decode`). TCP: protocol id 0; length 2 to
254 and equal to the bytes received; transaction id equal to the request's
(an answer to an earlier transaction is discarded and counted); unit id
and function echoed, or the exception form (function + 0x80, one code
byte); byte count equal to what the request implies; nothing beyond 260
bytes. RTU and `rtu_over_tcp`: the same without the header, with the CRC,
nothing beyond 256 bytes; an answer to a write also echoes its address and
quantity (functions 5, 6, 15, 16), so that the late answer of an abandoned
write is not taken for another. A frame with another unit id is dropped
(7.3). A frame that fails is a broken answer: `COMM_FAIL` (7.1), and on
`tcp` a close (7.3).

**Types.** As CS annex A: integers and floats of 16, 32 and 64 bits, 8-bit
halves, strings, separate byte and word order, values at odd addresses,
halves from separate registers, bit and field points, a value with a
validity bit.

**Block planning.** At most 125 registers or 2,000 bits per read, 123
registers or 1,968 bits per write, configurable lower; no merging across
tables, even where a device mirrors one table in another.

**Answers to outcomes.**

| Answer | On a read | On a write | Demotion |
| --- | --- | --- | --- |
| 01 illegal function | `ABSENT` for the request's points | REJECTED, `NOT_SUPPORTED` | No |
| 02 illegal address | On a merged read, the split form once (6.3); points refused again `ABSENT` | REJECTED, `INVALID_VALUE` | No |
| 03 illegal value | `ABSENT` (a read that splits an aligned value) | REJECTED, `INVALID_VALUE` | No |
| 04 server failure | `DEVICE_INVALID` marked a refusal of service (2.2), BAD; if every request of a full poll period after `startup_grace` gets it, the device is `REFUSING` (7.4) | REJECTED, `REJECTED_MODE` | No |
| 06 busy | No sample; the next poll reads again | REJECTED, `BUSY` | No |
| 0A gateway path unavailable | `COMM_FAIL` for that unit only | REJECTED, `COMM_FAIL` (not forwarded) | Yes, that unit |
| 0B gateway target failed to respond | `COMM_FAIL` for that unit only; on a `side_effect` range logged lost (7.3) | TIMEOUT, `NO_RESPONSE` (forwarded: executed or not is unknown; no close; R-19) | Yes, that unit |
| Other codes | `DEVICE_INVALID`, BAD; counted | DEVICE_ERROR, `DEVICE_FAULT` | No |
| Timeout, broken frame | `COMM_FAIL` | TIMEOUT, `NO_RESPONSE` (after send; 7.3) | Yes |

The decode result of each answer on a read (2.2): 01 and 03 `ABSENT`; 02
`SPLIT`; 04 `DEVICE_INVALID` with `reason` `REJECTED_MODE`; 06 `BUSY`; 0A `UNREACHABLE`; 0B
`TARGET_SILENT`; other codes `DEVICE_INVALID`; on a write, `REFUSED` with
the reason of the table, or `BUSY`, `UNREACHABLE` (0A) and `TARGET_SILENT`
(0B).

**Transport.** As 7.2 and 7.3. RTU framing over TCP (`rtu_over_tcp`) has no
transaction id: the rules of 7.2 for late answers apply (discard input,
quiet time), and a read timeout does not close the connection, except on a
`side_effect` range (7.3); a
gateway that forwards with delay may still deliver an answer late, which is
the residual risk of 7.3.

**Writes.** Function per point; fixed quantity and values; whole-word
masks without read-modify-write; clock blocks in one function 16 request;
the encodings of CS annex A.5. A device-side select over coils (one relay
in the survey) is room (X-1): its procedure is not in the documents
supplied.

**Device time.** Time companions (`source_time_from` with `epoch` or
`datetime`) are phase 2. Event records and record readers are room: a
register that moves an event pointer or clears on read is marked
`side_effect` or `no_read` from the first release, so that no poll can
corrupt a device's event pointer.

**Not in phase 2:** ASCII framing, UDP, vendor functions, broadcast.
