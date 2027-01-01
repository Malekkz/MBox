# tests

Tests that span several components, the code tests share, and the samples
that prove the test tooling works. Decisions: `docs/decisions.md`, D-10 to D-12.

## Layout

| Path | Content | Label |
| --- | --- | --- |
| `<component>/tests/` | Unit tests of one library; run in seconds | `unit` |
| `<component>/fuzz/` | Fuzz targets of one library, seed corpus in `corpus/<target>/` | `fuzz`, `unit` |
| `tests/integration/` | Tests that start real processes | `integration` |
| `tests/install/` | Tests of the staged install tree and the systemd units | `integration` |
| `tests/perf/` | Performance tests against stated budgets; the baseline medians of the gate in `baseline/` | `perf` |
| `tests/conformance.md` | Where each conformance test of the tag database contract is automated; checked by `scada-conformance-index` | `unit` |
| `tests/model/` | Model check of the sequence lock and the change ring for the Armv8 memory model, and the check that the ARM64 code matches it | `model`, `unit` |
| `tests/support/` | `scada::test-support` (start a process, wait on a condition, trace the system calls of a process, a temporary directory a killed test does not leave behind, the processors a thread runs on) and its cleaner `scada-test-cleaner`, and the corpus replay driver | |
| `tests/sanitizer-fixtures/` | Deliberate bugs, one per sanitizer finding | `sanitizer` |
| `tests/fuzz-sample/` | Toy parser with a planted bug, and its fuzz target | `fuzz`, `unit` |

The commands for each kind are in the top-level `README.md`, "Testing".

## Adding a test

Unit, integration or performance test, written with GoogleTest; `main()` comes
from the framework:

```cmake
scada_add_test(scada-foo-unit-test KIND unit
  SOURCES foo_test.cpp
  DEPENDS scada::foo)
```

An integration test starts its processes with `scada::test::ChildProcess`
(`support/include/scada/test/child_process.h`) and waits with
`wait_for_output`, `wait_for_error` or `wait_for_exit`, each with a timeout.
Do not sleep. Pass the command to start through `ENVIRONMENT`, as
`integration/CMakeLists.txt`
does, so that a cross build can run it through the emulator. Start processes
from the main thread of the test: a child of `ChildProcess` is killed when
the thread that started it ends, which is how it dies with a killed test
binary (decision D-48). Make temporary directories with
`scada::test::TempDirectory` (`support/include/scada/test/temp_directory.h`),
whose cleaner removes the directory if the test binary is killed. A test
that counts the page faults of a thread writing to the tag database keeps
its directory on tmpfs, as production does: set `on_tmpfs` in the fixture
(`DriverProcess`, `TagProcesses`), which makes it with
`TempDirectory::create_in(*tmpfs_shared_memory(), ...)` and fails where
`/dev/shm` is not a tmpfs. On a disk file system, writeback write-protects a
written page again, and the next write faults (decision D-332). These tests,
`IoCountedProcess` and `RealTimeSafety`, need a `/dev/shm` of normal size: a
container's default of 64 MiB can fail them with ENOSPC. Where
`vm.compact_unevictable_allowed` is 1, the kernel's compaction may move a
locked page under heavy load, and a touch by the scan thread while the
page is being moved waits for the move and counts as a minor fault
(decision D-357). When the count is not 0, `scada-io-counted`
writes `minflt-source:` lines that say what changed and when, and its
`minflt-env:` line gives that setting. The pipeline's integration shares
set it to 0 and configure with `SCADA_REQUIRE_NO_UNEVICTABLE_COMPACTION=1`,
so these tests fail at once there unless it reads 0. Elsewhere they run
with their bound of 0 whatever it reads, and a failure names it.

To show that code makes no system call, the program under test calls
`scada::test::mark_trace_begin()` and `mark_trace_end()` around it, and the
test runs the program with `scada::test::trace_marked_syscalls`
(`support/include/scada/test/syscall_trace.h`), which returns the system
calls made between the markers. `integration/rt_safety_integration_test.cpp`
does this for the real-time safe functions of the tag library. It works in
a native build without a sanitizer only; register such a test as that file
is registered.

A program that cannot carry the markers is traced by thread name:
`scada::test::trace_named_threads` follows every thread the program starts and
returns the system calls of those that take the name, one list per thread.
The program `scada-trace-threads NAME PROGRAM [ARGUMENT...]`
(`support/src/trace_threads_main.cpp`) does the same from the command line, so
that a test can start it in the place of the process it drives: it passes
SIGTERM on and prints the calls when the process has ended. Conformance test
29 of the driver interface contract runs `scada-io` this way
(`IoTracedProcess` in `integration/driver_scan_integration_test.cpp`).

Every traced test needs the kernel's permission to trace a child process. A
normal user has it, except where `kernel.yama.ptrace_scope` is 2 (tracing
needs `CAP_SYS_PTRACE`) or 3 (no process can be traced, root's included, until
a reboot). There these tests fail, rather than skip, and standard error gives
the reason: `syscall_trace: the kernel refuses to let this process be traced`.

### Load

The suite is expected to pass on 4 cores with a busy loop on every core,
`ctest -j8` in a loop and up to eight more test binaries in parallel
(load average up to about 20; decision D-56, issue #73). Tests wait on
conditions with a limit (WAIT_LIMIT, 30 s), and a test process that waits
for long writes its heartbeat or has a heartbeat timeout of 30 s
(`LOAD_HEARTBEAT_TIMEOUT_MS`), so that a stall of the machine does not
make a running process read as down.

Some tests check a time that is the subject of the test, and assume a
machine that gives each process the CPU within about a second:

- the contract's bounds: the 2,000 ms for a killed owner to read as down
  in `TagAccessProcesses.Conformance05A*`, the 95 % rate of
  `Conformance02ReferenceLoadWithFourReaders`, the gap within the heartbeat
  timeout of `ChangeRingProcesses.AKilledOwnerGivesAGapWithinItsHeartbeatTimeout`;
- tests with a short heartbeat timeout of a running process, such as
  `TagdService.Conformance20RestartLeavesTheOtherProcessRunning` (1,000 ms);
  `SimProcesses.AnOverloadedRunStopsPromptly` keeps the default of 3,000 ms;
- the unit tests of the fixture `AttachFixture`, whose processes write a
  heartbeat only when a test asks and have the default timeout of
  3,000 ms.

Beyond the stated load (load average 18 to 40, stalls of 3 s and more)
these fail now and then without a fault in the code, and the ctest
limits of `scada-tag-unit-test` (120 s; 35 s unloaded) and
`scada-model-code-shape-self-test` (60 s; 10 s of CPU) can be exceeded. The
tag sets of the load tests use a heartbeat timeout of 30 s, so that such
a stall does not make a running owner read as down.

A test whose writer could finish before its readers start holds the writer
until they run: `scada-sim run --hold` writes only after SIGUSR1
(`tag_access_integration_test.cpp`, `run_load`).

### Processors and root

To put a process or a thread on chosen processors, pin the main thread of
the test with `scada::test::PinnedThread`
(`support/include/scada/test/cpu_affinity.h`) before it starts them: a
process and a thread inherit the set of the thread that starts them.
`TagAccessSeparateCores.Conformance03*` runs the writer on one processor and
the readers on the others. It skips with fewer than 2 processors, unless
`SCADA_REQUIRE_SEPARATE_CORES=1`, which the pipeline sets: then it fails.
It is the CTest test `scada-tag-separate-cores-integration-test` of its
own. Its suite checks the processors once, before the test runs, and
ends the program with status 77, which `SKIP_RETURN_CODE 77` reports as
skipped (`scada/test/skip.h`, decision D-294);
`scada-tag-access-integration-test` leaves it out with GTEST_FILTER.

`TcpTransportIpv6.AnIpv6LiteralConnects` needs IPv6 on the loopback: it is
the CTest test `scada-driver-transport-test.TcpTransportIpv6`, skipped the
same way where no socket binds to `::1`, unless `SCADA_REQUIRE_IPV6=1`,
which the pipeline sets: then it fails. A test that only an unprivileged
caller can make, such as a refusal by TIOCEXCL, does that part in a forked
child that drops to nobody when the test runs as root, rather than skip
(`SerialTransport.AnotherOpenOfTheConnectedPortIsRefused`, #439).

Tests that need root have the label `root` instead of `integration`, and
`sudo ctest --preset root` runs them (decision D-42):
`scada-tag-observer-users-test` becomes other users;
`scada-request-queue-users-test` shows that only a requester's own user can
post to a driver's request queue (D-335);
`scada-conf-tagd-users-root-test` (conformance test 20 from configuration,
D-164) starts `scada-tagd` and a client as two users through
`scada-test-as-user`;
`scada-driver-refused-root-test` runs the driver as another user, once
under SCHED_IDLE that it may not leave (`scada-test-as-user --idle`, D-349);
`scada-tag-full-shm-root-test` (conformance test 11) mounts a small tmpfs
in a mount namespace of its own and never touches `/dev/shm`;
`scada-tag-false-trip-root-test` (conformance test 26) runs the readers of
`scada-tag-rt-reader` under SCHED_FIFO beside the reference load. Its
criterion for `SCADA_E_BUSY` gates only in a Release or RelWithDebInfo
build without a sanitizer (`SCADA_TAG_BUSY_GATE=1`, set by CMake); the dev
build prints the rate (decision D-57). It runs 10 s, or
`SCADA_CONFORMANCE_SECONDS`. It is a timing test and is registered only in
builds without a sanitizer (decision D-333). A sanitizer build registers
`scada-tag-rt-reader-sanitizer-smoke-test` instead, labelled `integration`:
the same processes at a quarter of the load, every thread under
SCHED_OTHER, so it needs no root. It checks clean exits, no sanitizer
report, no false trip and whole reads, and no rate or timing; it is not
conformance test 26. `sudo ctest --preset root-asan-ubsan` and
`sudo ctest --preset root-tsan` run the tests labelled `root` in the
`asan-ubsan` and `tsan` builds (decisions D-333, D-342). `scada-tag-huge-pages-root-test` (in
`tests/perf/`) reads one owner of 50,000 tags while it is written, with the
database on a tmpfs mounted `huge=never` and on one mounted `huge=always`,
and checks that the second really maps the region with huge pages; it
reports the figures and decides nothing (decision D-64).

`scada-io-gpio-sim-root-test` has the labels `root` and `board`: it runs
`scada-io` against a chip of the kernel's GPIO simulator, which it makes
through configfs and removes afterwards, also when it is killed (decision
D-345). It needs the `gpio-sim` module and configfs mounted at
`/sys/kernel/config`, and loads and mounts nothing itself; without them it
ends with status 77 and is reported as not run. It holds the CTest
resource lock `gpio-sim`, and prints the kernel it ran on. On a machine of
your own
where you may change the kernel: `sudo modprobe gpio-sim` (configfs is
usually mounted already; otherwise `sudo mount -t configfs none
/sys/kernel/config`), then `sudo ctest --preset root -R gpio-sim`. The
pipeline loads the module on its GitHub-hosted runners only and configures
with `SCADA_REQUIRE_GPIO_SIM=1`, which makes a missing module or chip fail
the test instead of skipping it (decision D-348). A self-hosted runner
must not load it.

`scada-io-gpio-sim-outputs-root-test` needs the same. It runs `scada-io` and
`scada-io-safe` with outputs on such a chip (#107 slice 107-g3d-2, D-411).
Its tests of the stop, of a line replaced or moved to another channel, and of
the stop step after a crash run the program under `scada-trace-lines`
(ptrace), which a sanitizer or a cross build does not have; those tests are
left out there. `order_violations` (`integration/line_order.h`) checks the
records: the safe write before the line is given up, the release before the
next request, one configuration of a held line.

`scada-io-gpio-sim-order-root-test` needs the same and is the **negative
control** of those checks. It runs `scada-gpio-line-order`, a test program that
is never installed, which takes and gives up a line in the right order and in
two wrong ones. The same tracer and checker must report each wrong one.
`scada-line-order-unit-test` checks the checker on records written by hand, and
`scada-trace-lines-test` how the tracer ends; neither needs `gpio-sim`.

The `gpio-sim` tests do not run under asan-ubsan or tsan: the pipeline does not
load the module in those jobs, so they are skipped there. The `gpio` backend's
logic runs under both on a kernel that the unit tests make up
(`libs/scada-io/tests/gpio_*_test.cpp`).

`scada-io-gpio-board-root-test` has the labels `root` and `board` too: it
runs `scada-io` with `scan: auto` on a real GPIO expander off the platform
bus (I2C, SPI or USB), which `gpio-sim` cannot give, and checks that the
channel runs on a helper thread (decision D-407). A board names the
expander's chip label and one input line when it configures:
`SCADA_IO_OFF_PLATFORM_CHIP=<label> SCADA_IO_OFF_PLATFORM_LINE=<offset or
name> cmake --preset dev`, then `sudo ctest --preset root -R gpio-board`.
Without them, or when the chip is missing or on the platform bus, it ends
with status 77 and is reported as not run, with the reason;
`SCADA_REQUIRE_OFF_PLATFORM_GPIO=1` at configure makes that a failure. It
prints the kernel and the chip's device path.

`scada-io-iio-dummy-root-test` has the same labels and runs `scada-io`'s
`iio` backend against a device of the kernel's IIO dummy driver, which it
makes in `/sys/kernel/config/iio/devices/dummy` and removes afterwards,
also when it is killed (decision D-403). It needs the `iio_dummy` module
(which pulls in `industrialio`, `industrialio-sw-device` and
`industrialio-configfs`) and configfs mounted; without them it ends with
status 77 and is reported as not run. The dummy's inputs are fixed values,
so each value is checked against the device's own `_raw`. It holds the
CTest resource lock `iio-dummy`. On a machine of your own: `sudo modprobe
iio_dummy`, then `sudo ctest --preset root -R iio-dummy`. The pipeline
loads the module on its GitHub-hosted runners only and configures with
`SCADA_REQUIRE_IIO_DUMMY=1` (the owner's approval on #107, D-403); a
self-hosted runner must not load it.

`scada-io-unit-root-test.systemd` (label `root`) runs `scada-io` in its
installed unit under systemd (decision D-417): it stages the install tree
into a directory of its own, puts the rendered unit and drop-ins in
`/run/systemd/system/` under a name of the run's own
(`scada-io-e2c-<pid>-<random>.service`) with one test drop-in that runs it
as nobody (65534) on the test's store, tag database and simulator in
`/dev/shm`, and removes every file and the runtime directory afterwards.
It covers the start under the unit's limits, an orderly stop, a `kill -9`
and its restart, and a first configuration over the descriptor limit,
which the unit does not restart. Where systemd is not the service manager
it ends with status 77 and is reported as not run; the pipeline configures
with `SCADA_REQUIRE_SYSTEMD=1`, so there it fails instead, and its step
`scada-io unit test cleanup` removes any such unit a killed run left. It
holds the CTest resource lock `scada-check-user`. On a machine of your
own, with systemd: `sudo ctest --preset root -R scada-io-unit`. Its
`.others` part checks the test drop-in's text without root or systemd.

### Performance gate

`ctest --preset perf` is the gate of the pipeline (decision D-57). A
performance test fails on a target, on every architecture; the pipeline
runs it in three shares per architecture, the jobs `perf (x86-64, share K
of 3)` and `perf (ARM64, share K of 3)`, which the job `perf` sums up
(D-126, D-270, D-303). `scada-tag-latency-perf-test`
(conformance test 27) also compares the median of each call with
`baseline/<processor>.txt` (lines `<call> <median ns>`, as the test prints
the calls) and fails above `SCADA_PERF_TOLERANCE` times it (2.0). A call the
baseline does not name is reported only. Its `read_many` items that give
`SCADA_E_BUSY` are counted apart and judged by the criterion of conformance
test 26, with the same bound and the same gate (`SCADA_TAG_BUSY_GATE`, set
in `tests/CMakeLists.txt`); any other error fails it (decision D-318). The baselines are the medians of 10
runs on fresh runners per architecture (decision D-57,
`docs/reports/phase-1.md`). Change a baseline only in a pull
request that says why, with the figures of the runs it comes from.

A conformance test of the contract (section 15) is listed in
`conformance.md` with the tests that automate it. The unit test
`scada-conformance-index` fails if a test of section 15 has none, if a test
named there does not exist, or if a test named `Conformance<NN>...` is not in
row NN.

Fuzz target: a source file that defines `LLVMFuzzerTestOneInput`, with at
least one seed input in `corpus/<name>/` next to it. Copy the entry point
from `fuzz-sample/fuzz/toy_parser_fuzz.cpp`; the suppression on it is needed
because libFuzzer fixes that name:

```cmake
scada_add_fuzz_target(foo_frame_fuzz
  SOURCES foo_frame_fuzz.cpp
  DEPENDS scada::foo)
```

In the `fuzz` build this is fuzzed for 60 s as test `foo_frame_fuzz`; the
helper adds it to `scada-fuzz-targets`, the one target that build makes
(D-280); no other executable is built there. In every other
build the seed corpus is replayed once as unit test
`foo_frame_fuzz-corpus`. When fuzzing finds a failing input, it is written to
`build/fuzz/.../<name>-work/artifacts/`; fix the bug and add that file to the
seed corpus.

## The samples that contain bugs

`sanitizer-fixtures/` (heap overflow, use after free, leak, signed overflow,
data race) and the toy parser in `fuzz-sample/` are wrong on purpose. Their
tests pass only when the tool reports the bug and the process fails. Do not
fix them, do not copy from them, and never link them into product code. The
fixtures are built only in the `asan-ubsan` and `tsan` builds and are not
covered by the `check` target.

## Passing the `check` target in a test

- After `ASSERT_TRUE(value.has_value())` the linter still reports the access
  to the optional. Write `if (!value.has_value()) { FAIL() << "why"; }`, or
  compare the optional itself: `EXPECT_EQ(child->wait_for_exit(limit), 0)`.
- `TEST` and `TEST_F` need no suppression for the `new` inside the macro.

## The install tests

`install/` holds three tests of the staged install tree (`docs/install.md`),
written as CMake scripts because they run tools, not C++:

- `install-stage` installs the build into `build/<preset>/tests/install/stage`.
- `install-layout` checks that tree against the directory layout of
  reference 4.4.
- `install-units-verify` runs `systemd-analyze verify` on every service unit
  in it. It needs `systemd-analyze` from systemd 250 or newer and fails
  without it.

```
ctest --preset dev -R '^install-'
```
