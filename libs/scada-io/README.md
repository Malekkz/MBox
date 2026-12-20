# libscada-io

The I/O HAL of `scada-io` (driver interface contract 13 and 14,
configuration schemas contract annex B; #107, D-305, D-307, D-308). It is the
one place of the code that knows a backend; `libscada-driver` sees only
`driver::Hal`.

What it does (slices 107-b1 and 107-b2):

- `IoHal::describe_channels` compiles the `io` keys of every backend into
  `ChannelBinding` and `PointBinding` (`scada/io/binding.h`): `backend`,
  `chip`, `device`, `scan`; each point's `line` or `channel`, `direction`,
  `active_low`, `bias`, `debounce`, `filter`, `clamp`, `profile`; each
  output's `at_start` and its write lists. It gives the codes of B.5:
  - CW-660: `scan: every_cycle` given explicitly;
  - CF-662: two points of one channel, chip or IIO device on one line;
  - CF-663: an output line that no output targets;
  - CW-664: every simulator channel;
  - CF-665: a profile against B.3's rules;
  - CF-666: a `gpio` chip named by number (`gpiochipN`) or by a `/dev/`
    path, not by its label (0.26.1).
  A key's bad value is CF-641 and a missing key CF-642, as DI 17.1 has them.
  An output without `at_start` is refused by the framework (CF-642, DI 13.5).
- The simulator backend (`backend: simulator`) runs from the process's own
  memory. Each input follows its profile (B.3; `scada/io/profile.h`) from the
  channel's latest open. Each output line keeps the last level written, from
  `at_start` at the open: `safe` drives the output's safe state, `hold` keeps
  the level found (0 in fresh memory).
- With `SCADA_IO_SIM_STATE` naming a state file (DI 14, D-307), the
  simulator's lines live in that file instead (`scada/io/sim_state.h`).
  The control tool `scada-io-sim` creates it and drives it: it sets inputs
  over their profiles, fails opens or calls, slows calls, refuses a line's
  writes, and reads every write attempt and level back. Each attempt is
  reported with its result (applied, or refused with no level stored) and
  its writer (`scada-io`, or `scada-io-safe` from the id its HAL is given).
  The open checks the file, takes its lock and finds the channel by name
  and each line by key. A `safe` output whose line the tool set to refuse
  makes the open FAILED, with the refused attempt reported (DI 13.5). In the
  cycle the backend only loads and stores atomics.
- A channel's report is a ring of the size `create --ring` gives. A full
  ring keeps its first attempts and counts the rest as dropped; it never
  wraps. A test of the fail-safe rules sizes the ring for the whole run and
  asserts `dropped 0`, or an attempt it relies on may be missing.
- The report may miss the attempt in progress when its writer is killed;
  the line's level is then the authority.
  `src/sim_state.cpp` is the one file of the library with raw access to
  mapped memory (coding standard section 9, D-309).
- `scada/io/sim_tool.h` is the tool's logic; `services/scada-io-sim` is its
  thin executable. Its usage: `scada-io-sim --help`.
- A `gpio` or `iio` channel is compiled and checked, and marked as not run
  until its backend is built (slices 107-g and 107-h). Opening one is FAILED.

Not in this library: the `scada-io` and `scada-io-safe` programs and their
unit. Neither is installed before slice 107-e2 (D-305, the install gate);
the install layout check asserts that.

After a shutdown, a line whose output was released holds no promised level
(O-20, B.4).

## Testing

```
cmake --build --preset dev --target scada-io-unit-test
ctest --preset unit -R scada-io
ctest --preset integration -R scada-io-sim
```

- `describe_test.cpp`: every key and code, with a tree that gives it and one
  that does not.
- `profile_test.cpp`: each profile type at chosen times; `random` against
  SplitMix64's published outputs.
- `hal_test.cpp`: the simulator's open, reads and writes; FAILED for a
  backend not built.
- `sim_layout_test.cpp`, `sim_state_test.cpp`: the state's layout, each
  refused open, positions checked at each use, the ring, refused attempts
  and writers, a slot changed by something other than a writer, the lock.
- `sim_hal_test.cpp`: the backend on the shared state.
- `sim_command_test.cpp`, `sim_tool_test.cpp`: the tool's commands and its
  arguments.
- `sim_process_test.cpp` (`scada-io-sim-process-test`, integration): the
  `scada-io-sim` executable and the backend as two processes on one state.
- `corpus_test.cpp`: the corpus's pinned `io.json` files compile, and the
  two views of every output agree (D-124): the fail-safe keys and `at_start`
  that validation resolved are the ones the compile carries.

The fuzz targets (`fuzz/`): `io_describe_fuzz` runs the compile over
expanded files, with the corpus's `io.json` files as seeds;
`io_sim_command_fuzz` runs the tool's command parser; `io_sim_header_fuzz`
runs the state header's check. Build it with the `fuzz`
preset (see the top-level `README.md`, "Testing").
