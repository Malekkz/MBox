# libscada-io

The I/O HAL of `scada-io` (driver interface contract 13 and 14,
configuration schemas contract annex B; #107, D-305, D-307, D-308,
D-345, D-350, D-403). It is the
one place of the code that knows a backend; `libscada-driver` sees only
`driver::Hal`.

What it does (slices 107-b1, 107-b2, 107-g and 107-h1):

- `IoHal::describe_channels` compiles the `io` keys of every backend into
  `ChannelBinding` and `PointBinding` (`scada/io/binding.h`): `backend`,
  `chip`, `device`, `scan`; each point's `line` or `channel`, `direction`,
  `active_low`, `bias`, `debounce`, `filter`, `clamp`, `profile`; each
  output's `at_start` and its write lists. It gives the codes of B.5:
  - CW-660: `scan: every_cycle` given explicitly;
  - CF-662: two points of one channel, chip or IIO device on one line;
  - CF-663: an output line that no output targets;
  - CW-664: every simulator channel;
  - CF-667 and CW-668: more points than a coordinated restart can read in
    time, or may not, in a file with an output (D-355);
  - CF-665: a profile against B.3's rules;
  - CF-666: a `gpio` chip named by number (`gpiochipN`) or by a `/dev/`
    path, not by its label (0.26.1).
  - CF-669: a `gpio` chip label or line name of 32 bytes or more, which the
    kernel's field cannot hold (D-387). The backend still refuses one at
    open, for a tree validated before this code (D-345).
  - CF-670 is withdrawn (D-412): an analog input's `filter` and `clamp`
    are compiled to the framework's analog rule, which clamps the scaled
    value and then filters it (DI 5.1 step 4).
  - CF-671, in the check mode only: an output on an `iio` channel, on a
    channel with `scan: helper`, or on a `gpio` channel where the build has
    no `gpio` backend (D-355, D-411). `scada-io`'s start runs such a channel
    as not run, by the same rule.
  - CW-673: an output of a `gpio` channel with an explicit `every_cycle`.
  - CF-672: `invert: true` on any point of a scada-io channel, input or
    output, or on one of its `bits` (#664); a line's inversion is `active_low`, which the simulator
    applies as gpio does (CS B.3).
  A key's bad value is CF-641 and a missing key CF-642, as DI 17.1 has them.
  An output without `at_start` is refused by the framework (CF-642, DI 13.5).
- The simulator backend (`backend: simulator`) runs from the process's own
  memory. Each input follows its profile (B.3; `scada/io/profile.h`) from the
  channel's latest open; an input without one is `constant` 0, and an output
  takes none (CF-665). A `line` point is a digital line, a BOOL tag unless it
  gives `value_type`, as on `gpio`; a `channel` point is FLOAT64 (D-361). A simulator has no kernel, so a digital input's
  `debounce` is always done in the decode, as below (D-350). Each output line keeps the last level written, from
  `at_start` at the open: `safe` drives the output's safe state, `hold` keeps
  the level found (0 in fresh memory). An open after the channel went away
  (a REOPEN, DI 13.5; D-351) drives every output that has a safe state to
  it, `at_start: hold` included.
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
- The `gpio` backend (slices 107-g, D-345, and 107-g3, D-411; `src/gpio_backend.cpp`
  over `scada/io/gpio_kernel.h`), through the GPIO character device's
  version 2:
  - It is built where `<linux/gpio.h>` has version 2 (Linux 5.10 or later;
    CMake option `SCADA_IO_GPIO`, on by default). Without it a `gpio` channel
    is not run, and its `driver-channel-not-run` record says why.
  - Outputs (D-411), on the scan thread only. With `scan: helper` the check
    mode refuses them (CF-671) and a start does not run the channel. Lines are
    driven push-pull.
    - Each output line has a request of its own. An output with a level at
      the open (its safe state, or the level kept over a generation change)
      is requested at it; a `hold` one is requested as it is, its level read,
      and then kept as an output at that level.
    - A write is one `set values` call. An OK says that the kernel took the
      value, not that the line has it: Linux 6.12 and before, and some
      controllers' drivers after it, drop the controller's error. An output
      that must be confirmed needs a `feedback` line.
    - A write that fails is its line's alone: the others still go.
    - Name a line the same way in every version, by its offset or by its
      name: a change from one to the other is taken as another line, so the
      output takes its `on_shutdown` and then its `at_start` (D-404, D-411).
    - A generation change or a reload hands the lines over (D-404, D-411):
      an output whose line is the same stays in its request, untouched. A
      request of inputs is kept when none of its lines changes, else made
      again whole, and the kernel's debounce of its lines starts again. A
      hand-over that fails is one WARNING, "gpio channel not handed over"
      (MESSAGE_ID `io-gpio-channel-not-handed-over`), with CHANNEL, REASON
      and POINTS; the channel is then closed and opened again, each
      output that has a safe value at it.
    - The level found at a `hold` open is shown as the output's target,
      UNCERTAIN, until the first write (D-411).
    - `hold` needs a controller that can read back an output line; where it
      cannot, use `at_start: safe`.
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
    no permission. ABSENT: no chip of the label,
    no line of the name or offset. One WARNING record, "gpio channel not
    opened" (MESSAGE_ID `io-gpio-channel-not-opened`), with CHANNEL, REASON
    and POINTS, each time the reason changes. The simulator backend's
    refusal is `io-sim-channel-not-opened`.
  - **Where its calls run** (DI 13.1, 13.5; slice 107-f3, D-407). The open
    reads where the chip sits from the system file system: the chip's
    device under `/sys/bus/gpio/devices/gpiochipN`, then each device above
    it. A chip whose every device above with a bus is on the `platform` bus
    is memory-mapped; one with a device on another bus (an I2C, SPI or USB
    expander, or a multi-function device on such a bus) sits off the
    platform, and so does one whose bus cannot be read or whose device is
    not under `/sys/devices`. Then:
    - `scan: auto` runs a memory-mapped chip on the scan thread and any
      other chip on a helper thread (`io-channel-placement` WHY
      `auto_platform` or `auto_off_platform`);
    - `scan: helper` always runs on a helper, `scan: every_cycle` always
      on the scan thread (CW-660 warns of it, CW-673 for each output, and
      `io-outputs-bus-may-stall` at the open of a chip off the platform);
    - the call bound is 10 ms on a memory-mapped chip, and the cap, 5 s, on
      any other, whatever the thread (D-407): user space cannot read an
      expander's bus timeout or its transfers per call. A helper whose call
      does not return within the bound plus 1 s is a stall (D-359), so a
      kernel call longer than 5 s is called a stall early; its late result
      is still applied.
    - `io-channel-placement` names the bus in BUS: `platform`, `i2c`,
      `spi`, `usb`, `other` or `unknown` (`none` for the simulator).

    - a hand-over that changes `scan` or the chip moves the channel to
      where `next` runs (DI 13.5, D-407).

    To see where a chip sits: `readlink -f /sys/bus/gpio/devices/gpiochipN`;
    each directory above it with a `subsystem` link names its bus.
  - Only a channel of inputs runs on a helper. A channel with outputs that
    needs a helper thread is refused for them, before any line is requested
    or released: a helper serves no output (DI 13.1, D-411). The record is
    `io-outputs-not-served` at ERROR, with CHANNEL, OUTPUT and REASON, once
    per reason.
  - **Refused for good** (DI 13.5, `REFUSED`; #675, D-416). An open that no
    retry can change answers REFUSED: such an output, a channel that is not
    the backend's, a chip label of 32 bytes or more, a kernel with no GPIO,
    one whose chips all lack the character device, and one without the
    version 2 interface (ENOTTY, or EINVAL from the line-info probe). The
    record is at ERROR with REMEDY: fix the configuration or the unit, then
    commit or restart `scada-io`. `scada-io` tries again only at the
    channel's maximum back-off; the stop step does not try again and fails.
    These stay FAILED, tried again at the back-off: a line in use (EBUSY),
    EPERM or EACCES, a line request's EINVAL, some chips without the
    character device yet (one being registered), and a chip's bus that
    could not be read.
  - **Debounce in the kernel, else in the decode** (DI 13.1; #524, D-350).
    A request whose debounce the kernel refuses (EINVAL, or ENXIO where the
    line gives the kernel no interrupt) is made again with a debounce of 0
    on its debounced lines, which clears a debounce the kernel may have set
    on the controller before refusing; on EINVAL to that, with no debounce
    attribute. If it is granted, those lines are debounced in the decode
    and the open is OK, with one NOTICE, "gpio debounce in the decode"
    (MESSAGE_ID `io-gpio-debounce-in-decode`), with CHANNEL, POINTS, REASON
    (the errno), PERIOD and SCAN_PERIOD (the scan period of the
    configuration the channel was opened with, so not a later live
    re-time's), and NOTE when a duration is shorter than it; once per
    change, not at every reopen. After a live re-time both can be stale
    until the channel's next open. If it is
    refused, the open fails with that refusal's own reason. All the
    debounced lines of a refused request go to the decode.
  - **The decode's debounce** (`scada/io/debounce.h`): a duration on
    CLOCK_MONOTONIC, never a count of cycles. A change is taken when every
    sample since the first one at the new level has held it for the
    duration; one sample back cancels it. So a change is seen after at most
    the duration plus one scan period, and a bounce shorter than the scan
    period is not seen at all: the decode samples once a cycle. The first
    sample after an open, and after a failed read, is taken at once. While
    a change is pending the old level stays GOOD, and a change is stamped
    at the cycle that takes it. A live re-time ends no channel, so a
    pending change keeps its time. The clock is read once a cycle, only on
    a channel with such a line; nothing is allocated.
  - The read of the cycle is one `get values` call per request, and
    allocates nothing. A failed call gives no sample. A chip removed after
    the open makes the read answer GONE (ENODEV, DI 13.5): the channel is
    closed and opened again by its chip's label when the chip is back,
    without a restart (D-346). The framework ends a channel with outputs
    too (D-351), and the backend's writes answer GONE as its reads do. This
    relies on the kernel answering ENODEV to a request's `get values` and
    `set values` once its chip is removed. Recent kernels' GPIO character device does, and the gpio-sim
    test checks it on the pipeline's kernels; an older kernel may not
    notice the removal, and the read then fails otherwise (FAILED) or
    keeps answering, so the chip is not found again without a restart.
- The `iio` backend, analog inputs only (slice 107-h1, D-403;
  `src/iio_backend.cpp` over `scada/io/iio_sysfs.h`), through the system
  file system's IIO bus (`/sys/bus/iio/devices`), one single value per read.
  No kernel header is needed, so it is in every build.
  - The device is found by its `name` attribute, never by its number
    (`iio:deviceN`), so a device plugged back in under another number is
    found again. Each point's `<channel>_raw` attribute is opened at the
    open and held until the close, one descriptor per point; the points of
    a disabled device are not opened (3.5).
  - The open is ABSENT when the kernel has no IIO bus, no device has the
    name, a point's channel is not on it, or the device goes away while
    opening (ENOENT, ENODEV); FAILED when two devices have the name, a
    device's name cannot be read and none matched, a channel has only
    `_input` ("channel {c} has no `_raw` (only `_input`); not supported":
    a processed value would be scaled twice), a channel name is not an
    attribute name (only letters, digits, `_` and `-`, so no configuration text
    reaches another file), and for EACCES or any other error. One WARNING
    record, "iio channel not opened" (MESSAGE_ID
    `io-iio-channel-not-opened`), with CHANNEL, REASON and, when it
    concerns one, POINTS; once per change of the reason, not at every
    retry.
  - Every `iio` channel is read on a helper thread (DI 13.1), with a call
    bound of 1 s (`IIO_CALL_BOUND_NS`), fixed: a site whose converter is
    slower needs a per-channel key, ruled when one appears.
  - The read of the cycle is one `pread` at offset 0 per point, which makes
    the driver take a new value, and allocates nothing. The sample is the
    converter's integer as a binary64; `scale` (CS 4.7) does the rest. A
    text that is not an integer of at most 2^53 in magnitude is that
    point's DEVICE_INVALID (`iio::parse_raw`, fuzzed by `io_iio_raw_fuzz`).
    A read interrupted by a signal is made once more. ENODEV is GONE (the
    device went away), any other error FAILED, both with no sample. On a
    helper, GONE is a failed call until 107-f2 (DI 13.5).
  - `filter` and `clamp` are compiled and not applied yet (107-h3).

Not in this library: the `scada-io` and `scada-io-safe` programs
(`services/`), which are thin mains over it, and their unit. They are
installed together (D-305, D-414), and the install layout check asserts
that.

After a shutdown, a line whose output was released holds no promised level
(O-20, B.4).

## Testing

```
cmake --build --preset dev --target scada-io-unit-test
ctest --preset unit -R scada-io
ctest --preset integration -R scada-io-sim
```

`conformance.md` maps each test of driver interface section 15 to the tests
that run it for `scada-io` with its simulator, or to the framework's or a
protocol's index; `scada-io-conformance-index` (a unit test) checks it
against the contract and the sources (#107).

- `describe_test.cpp`: every key and code, with a tree that gives it and one
  that does not.
- `profile_test.cpp`: each profile type at chosen times; `random` against
  SplitMix64's published outputs.
- `debounce_test.cpp`: the decode's debounce at given times: the first
  sample, the duration less 1 ns and the duration, a bounce back, 0, the
  reset, durations below, equal to and above the scan period, a re-time
  while a change is pending.
- `hal_test.cpp`: the simulator's open, reads, debounced inputs and
  writes; FAILED for a backend not built (`gpio` without version 2).
- `iio_backend_test.cpp`: the `iio` backend on a directory laid out as the
  IIO bus's (`iio::SysfsTree`), with errors a real bus gives added by a
  wrapper: the device found by its name, each refused open with its
  outcome and one record, no descriptor left open, the reads, a value that
  is not one, GONE, FAILED and EINTR, the placement; `parse_raw`'s
  accepted and refused texts.
- `iio_alloc_test.cpp` (`scada-io-iio-alloc-test`, not in the sanitizer
  builds): 10,000 reads of an `iio` channel allocate nothing, with failed,
  interrupted and invalid reads among them.
- `gpio_backend_test.cpp`: the `gpio` backend on a made-up kernel
  (`gpio_fake_kernel.h`; no test machine has a GPIO chip): the chip found by
  its label, each line's settings in its request, the split into requests,
  disabled devices, every refusal with its record, the release of every
  line, the reads; a refused debounce retried with 0 (a debounce left on
  the controller cleared), then with none, the decode's record, a bouncing
  line filtered, the reset of a failed read, one clock read per read.
- `gpio_output_test.cpp`: the backend's outputs on the same kernel: the
  level each open gives and what it does to the line on the way, a held
  line, the requests, an open that fails at each step, the writes, a chip
  that goes at each write.
- `gpio_alloc_test.cpp` (`scada-io-gpio-alloc-test`, not in the sanitizer
  builds): 10,000 reads of a `gpio` channel allocate nothing, also with
  lines debounced in the decode, nor do 10,000 cycles of writes.
- `scada-io-gpio-sim-hal-root-test` (`tests/integration/`, labels `root` and
  `board`): the backend's outputs on `gpio-sim`, with no process.
- `scada-io-gpio-sim-order-root-test` (`tests/integration/`, labels `root` and
  `board`): the negative control of the order checks of the next test.
- `scada-io-gpio-sim-outputs-root-test` (`tests/integration/`, labels `root`
  and `board`): the processes `scada-io` and `scada-io-safe` driving outputs
  on `gpio-sim`, some under `scada-trace-lines`, which reads each line's level
  as the process gives it up (D-411).
- `scada-io-gpio-sim-root-test` (`tests/integration/`, labels `root` and
  `board`): `scada-io` against a chip of the kernel's GPIO simulator,
  `gpio-sim`, made through configfs; it needs the module loaded and is
  reported as not run without it (`tests/README.md`).
- `gpio_backend_test.cpp`, `GpioPlacement` and `GpioBackend.APlacement…`:
  the placement of every `scan` on every kind of bus, on the fake kernel,
  and `placement` answering from the state without the kernel (D-407).
  `gpio_kernel_test.cpp`: `gpio::chip_bus` on trees built in the shape of
  `/sys`.
- `scada-io-gpio-board-root-test` (`tests/integration/`, labels `root` and
  `board`): `scada-io` with `scan: auto` on a board's GPIO expander off the
  platform bus, run on a helper thread. The board names the chip's label
  and one input line in the configure step's environment,
  `SCADA_IO_OFF_PLATFORM_CHIP` and `SCADA_IO_OFF_PLATFORM_LINE`. Without
  them, or without such a chip, it is reported as not run with the reason;
  with `SCADA_REQUIRE_OFF_PLATFORM_GPIO=1` it fails instead. It prints the
  chip's device path, which names its bus.
- `scada-io-iio-dummy-root-test` (`tests/integration/`, labels `root` and
  `board`): `scada-io` against a device of the kernel's IIO dummy driver,
  `iio_dummy`, made through configfs: values, a device that appears later,
  a channel not on the device, a processed-only channel, and the device
  removed while it is read (`tests/README.md`).
- `sim_layout_test.cpp`, `sim_state_test.cpp`: the state's layout, each
  refused open, positions checked at each use, the ring, refused attempts
  and writers, a slot changed by something other than a writer, the lock.
- `sim_hal_test.cpp`: the backend on the shared state.
- `tag_type_test.cpp`: the tag set and the compile give every `io` point
  without `value_type` one type: a tree validated by `scada-conf`, its `io`
  file compiled with the I/O HAL (D-361).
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
runs the state header's check; `io_iio_raw_fuzz` runs the parse of an IIO
`_raw` value. Build it with the `fuzz`
preset (see the top-level `README.md`, "Testing").
