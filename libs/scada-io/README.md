# libscada-io

The I/O HAL of `scada-io` (driver interface contract 13 and 14,
configuration schemas contract annex B; #107, D-305, D-307, D-308,
D-345). It is the
one place of the code that knows a backend; `libscada-driver` sees only
`driver::Hal`.

What it does (slices 107-b1, 107-b2 and 107-g):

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
- The `gpio` backend, inputs only (slice 107-g, D-345; `src/gpio_backend.cpp`
  over `scada/io/gpio_kernel.h`), through the GPIO character device's
  version 2:
  - It is built where `<linux/gpio.h>` has version 2 (Linux 5.10 or later;
    CMake option `SCADA_IO_GPIO`, on by default). Without it a `gpio` channel
    is not run, and its `driver-channel-not-run` record says why.
  - A `gpio` channel with an output is not run in this build: outputs come
    with their fail-safe rules (107-c2b). None of its lines is requested.
  - The open finds the chip by its label among the chips' character
    devices, never by number, and requests the input lines of the enabled
    devices (DI 3.5): at most 64 lines and 10 attribute sets a request,
    with `active_low`, `bias` and `debounce` in the request. `bias: none`
    leaves the line's bias as it is. Every line a failed open requested is
    released.
  - **A bias the controller cannot set is ignored, not refused**: the
    kernel grants the request and the line floats. On such a controller a
    site that relies on `bias` needs an external pull-up or pull-down
    resistor.
  - FAILED, never half open: a kernel without GPIO, its character device or
    version 2; two chips with the label; a chip that could not be read when
    none matched; a label or line name longer than the kernel's 31 bytes;
    two lines of one name; two points on one line; a line in use (EBUSY);
    no permission; a debounce the kernel refuses (EINVAL, or ENXIO where
    the line gives the kernel no interrupt); a chip that needs
    a helper thread (`scan: helper`, or `scan: auto` on a chip not on the
    platform bus), which this build has not. ABSENT: no chip of the label,
    no line of the name or offset. One WARNING record, "gpio channel not
    opened" (MESSAGE_ID `io-gpio-channel-not-opened`), with CHANNEL, REASON
    and POINTS, each time the reason changes. The simulator backend's
    refusal is `io-sim-channel-not-opened`.
  - **Debounce only in the kernel.** A `debounce` the kernel refuses fails
    the open: debounce in the decode, which DI 13.1 asks for where the
    controller cannot, is not built yet (#524). This build is not fully
    conformant on debounce.
  - The read of the cycle is one `get values` call per request, and
    allocates nothing. A failed call gives no sample; a chip removed after
    the open stays FAILED until `scada-io` restarts (#525).
- An `iio` channel is compiled and checked, and marked as not run until its
  backend is built (slice 107-h). Opening one is FAILED.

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
- `gpio_backend_test.cpp`: the `gpio` backend on a made-up kernel
  (`gpio_fake_kernel.h`; no test machine has a GPIO chip): the chip found by
  its label, each line's settings in its request, the split into requests,
  disabled devices, every refusal with its record, the release of every
  line, the reads.
- `gpio_alloc_test.cpp` (`scada-io-gpio-alloc-test`, not in the sanitizer
  builds): 10,000 reads of a `gpio` channel allocate nothing.
- `scada-io-gpio-sim-root-test` (`tests/integration/`, labels `root` and
  `board`): `scada-io` against a chip of the kernel's GPIO simulator,
  `gpio-sim`, made through configfs; it needs the module loaded and is
  reported as not run without it (`tests/README.md`).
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
