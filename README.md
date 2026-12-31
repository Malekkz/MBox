# MBox

MBox is a SCADA node that runs on one embedded Linux PC per site: it collects
and logs data, controls field devices, and serves a web HMI and a local CLI.

Status: design baseline frozen (version 1.0). Phase 0 (foundations) is
built: the build skeleton, its checks and the common library
(`libs/scada-common`: status and result types, logging, clocks). Phase 1 (data
plane) has started: the binary layout of the tag database, the tag-set
definition, the header builder, attach and tag read and write
(`libs/scada-tag`), the daemon that creates the database and watches
liveness (`scada-tagd`), and the simulator writer (`scada-sim`).

## Where things are

| Path | Content |
| --- | --- |
| `docs/reference-architecture.md` | The design baseline. Start here. |
| `docs/contracts/` | Interface contracts between the parts. |
| `docs/decisions/` | Log of decisions taken during the build, one file per decision; format in `docs/decisions.md`. |
| `docs/coding-standard.md` | C++ coding standard, focused on memory safety. |
| `docs/install.md` | Installing the staged tree on a test machine by hand. |
| `libs/` | Libraries, one directory each (`lib<name>`). All logic lives here. |
| `services/` | Thin executables, one per service. |
| `tools/` | Developer and operator tools. |
| `tools/check/` | The `check` target: formatter, linter, banned-function and `SCADA_RT` checks. |
| `.clang-format`, `.clang-tidy` | Layout and lint rules. |
| `.github/workflows/pipeline.yml` | The pipeline that gates every pull request. |
| `tests/` | Tests that span several components, and the test layout. |
| `cmake/` | Build helpers and toolchain files. |
| `third-party/` | Dependency list, licence allow-list, vendored code. |
| `deploy/` | Templates for systemd units and service users, directories created at boot, and the parts of the install tree that belong to no component. |
| `docs/templates/component-README.md` | Template for a component's `README.md`. |
| `CLAUDE.md` | Rules for every change: code, tests, documentation, review. |
| `.github/issues-seed/` | The phase 0 and phase 1 issues, ready to create. |
| `scripts/create-issues.sh` | Creates those issues on GitHub. |
| `scripts/measure-seqlock.sh` | Measures the read retry window and the rate of `SCADA_E_BUSY` on this machine (decision D-31). |
| `scripts/run-ctest-test.sh` | Runs one CTest test directly, without its time limit, for the 10-minute runs (decision D-57). |
| `scripts/measure-arenas.sh` | Measures a 5-channel driver's malloc arenas, VmPeak and VmHWM at a generation change, with the default arenas and with `MALLOC_ARENA_MAX=1` (decision D-263). |
| `scripts/probe-gpio-sim.sh` | Says, read only, whether this machine's kernel has the gpio-sim module, configfs and the GPIO bus, for the gpio-sim test; the pipeline runs it in each architecture's `unit` share (#107, decision D-345). |
| `scripts/probe-iio-dummy.sh` | Says, read only, whether this machine's kernel has the IIO dummy driver (`iio_dummy`) and the IIO modules and configfs support it needs, and how the kernel was configured for them, for a process test of the `iio` backend; the pipeline runs it in each architecture's `unit` share. It loads nothing: loading the driver is the owner's decision (#107). |
| `docs/reports/` | Phase reports: the figures a phase is accepted on. |

## Building

Needs CMake 3.21 or newer and GCC or Clang with C++20 support. The first
configuration of a build directory downloads GoogleTest 1.17.0 (checked
against a fixed hash); to build without network access, pass
`-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=<unpacked release>`.

```
cmake --preset dev          # configure
cmake --build --preset dev  # build
ctest --preset dev          # unit and integration tests
```

Other presets: `release` (optimised, with the release flags of the coding
standard, section 2) and `perf` (the same flags with debug information, runs
performance tests only). `clang-dev` and `clang-release` are `dev` and
`release` built with Clang: they set the compiler and nothing else, which
`tools/check/clang_presets.py` checks (decision D-295). Configuration stops
if the compiler does not support a required flag.

Every build checks the third-party dependencies against
`third-party/dependencies.json` and the licence allow-list, and stops if one
is unlisted or its licence is not allowed. It writes the licence report and
the software bill of materials to `build/<preset>/reports/`, and the staged
install tree carries both in `usr/share/doc/scada/`. To add a
dependency, see `third-party/README.md`.

The tests need `systemd-analyze` from systemd 250 or newer, to check the
generated service units.

Staged install tree: `cmake --install build/dev --prefix stage` writes an
image of the paths the software owns on the target (`usr/bin`, `etc/scada`,
`var/lib/scada` and so on) under `stage/`. See `docs/install.md`.

ARM64: on an ARM64 machine the same presets build natively. To cross-compile,
put a GNU cross toolchain (`aarch64-linux-gnu-g++`) on `PATH` and use the
presets `dev-arm64` or `release-arm64`. Tests of a cross build run if an
emulator is given at configure time with
`-DCMAKE_CROSSCOMPILING_EMULATOR="<emulator>;<arguments>"`.

## Testing

Every test has one kind label: `unit`, `integration`, `perf`, `model`,
`sanitizer` or `fuzz`; a perf test also has its share's, `perf-share-1`,
`perf-share-2` or `perf-share-3` (decisions D-270 and D-303). `ctest` prints the time per label at the
end of a run.

| Command | Runs |
| --- | --- |
| `ctest --preset dev` | Unit and integration tests (not `perf` or `model`) |
| `ctest --preset unit` | Unit tests only (uses the `dev` build) |
| `ctest --preset integration` | Integration tests only (uses the `dev` build) |
| `sudo ctest --preset root` | Tests that must run as root to become other users (label `root`, uses the `dev` build); the other presets leave them out. Run by hand, it leaves `build/dev/Testing` owned by root, so that a later unprivileged `ctest --preset dev` cannot write its log there: `sudo chown -R "$USER" build/dev/Testing` afterwards. The pipeline runs it on GitHub-hosted runners only, which are discarded after the job; a self-hosted runner must not run it |
| `sudo ctest --preset root-asan-ubsan` | The same tests in the `asan-ubsan` build (decision D-333). Conformance test 26 is not among them: it runs only in builds without a sanitizer, and the `asan-ubsan` build has `scada-tag-rt-reader-sanitizer-smoke-test` in its place, which needs no root. Afterwards `sudo chown -R "$USER" build/asan-ubsan`, as above |
| `sudo ctest --preset root-tsan` | The same tests in the `tsan` build (decision D-342), with the same exception for conformance test 26. Afterwards `sudo chown -R "$USER" build/tsan`, as above |
| `ctest --preset perf` | Performance tests, in the `perf` build |
| `ctest --preset model` | Model check of the sequence lock, the change ring and the repair after an owner restart (conformance test 4); needs herd7, see `tests/model/README.md`. Only this preset runs it. |
| `ctest --preset asan-ubsan` | Unit and integration tests under AddressSanitizer with leak detection and UndefinedBehaviorSanitizer |
| `ctest --preset tsan` | Unit and integration tests under ThreadSanitizer |
| `ctest --preset asan-ubsan-integration`, `ctest --preset asan-ubsan-unit` (and the same for `tsan`) | The tests labelled `integration`, and every other test of the preset (decision D-284) |
| `ctest --preset P-share-unit`, `P-share-drivers`, `P-share-integration` (P `dev`, `release`, `asan-ubsan`, `tsan`) | The three shares of a preset that the pipeline runs as separate jobs: every test not labelled `integration`; the driver's process suites (`scada-driver-process-integration-test`); every other integration test. Together they hold every test of P once (decision D-302) |
| `ctest --preset fuzz` | Every fuzz target for 60 s each; needs Clang. `cmake --build --preset fuzz` builds only the fuzz targets (`scada-fuzz-targets`, decision D-280), so the `fuzz` build has no other test |

Each preset has its own build directory, so configure and build it first, for
example `cmake --preset tsan && cmake --build --preset tsan`. The sanitizer
presets also run tests that prove each sanitizer catches a deliberate bug.
Change the fuzzing time with `-DSCADA_FUZZ_SECONDS=<seconds>` at configure
time. The `check` target is not a test; how its linter selects files on a
pull request is described under "Checking" below, and its self-test is
`ctest --preset dev -R scada-check-selection-test`. The pipeline splits a
full clang-tidy lint across eight jobs; the self-test of that split, on its
own lists and on the translation units of the source tree, is
`ctest --preset dev -R scada-check-shares-test` (see "Pipeline"). Where
tests live and how to add one is in `tests/README.md`.

## Checking

```
cmake --build --preset dev --target check
```

Runs clang-format, clang-tidy, the banned-function check and the `SCADA_RT`
check over all C++ sources and fails on any finding. Needs Python 3.8 or newer
and clang-format, clang-tidy and clang-query 18 or newer. See
`tools/check/README.md`.

How clang-tidy selects files: by default it lints every translation unit.
Configured with `-DSCADA_CHECK_TIDY_BASE=<revision>`, it lints only the
units that changed since the merge base of that revision and `HEAD`, and the
units that include a changed file, directly or through other headers, as
the compiler's dependency output (`-M`) reports it. It lints everything when
`.clang-tidy`, a CMake file or preset, a toolchain file, the pipeline, the
setup action, `tools/check/`, `third-party/` or a `*.in` file changed, when a
header was deleted or renamed, and when the changed set cannot be worked out
(no merge base, a shallow clone, an error). The first line of its output
names the mode, the reason and the number of units. The pipeline sets the
option on a pull request; a push to `main` lints everything. The formatter,
banned-function and `SCADA_RT` checks always run on every file. Clear the
option with `-DSCADA_CHECK_TIDY_BASE=` (decision D-67).

The target is one run of all four checks, also when clang-tidy lints
everything. The pipeline runs it in parts with five further options, which
are empty by default: `SCADA_CHECK_ONLY` (a list of `format`, `tidy`,
`banned`, `rt`), `SCADA_CHECK_TIDY_SHARE` (`K/N`: lint only share K of N of
the selected units), `SCADA_CHECK_TIDY_RECORD` (a file the share writes
what it linted to), and `SCADA_CHECK_QUERY_SHARE` and
`SCADA_CHECK_QUERY_RECORD`, the same for the banned-function and `SCADA_RT`
checks over every unit. See `tools/check/README.md`, "Splitting the lint
across jobs" (decisions D-68, D-303).

## Pipeline

`.github/workflows/pipeline.yml` runs on every pull request and on every push
to `main`. On a pull request it runs when one is opened, reopened or pushed
to, when a draft is marked ready, when its base branch changes, and when it
is given the label `ci: full`; an edit of only the title or the description,
or another label, runs no job (D-112). Each job is one check on the pull
request, and each runs the commands above and nothing else:

| Check | Runs | Machine |
| --- | --- | --- |
| `build and test (A, S)` | For A `x86-64` and `ARM64`, S `unit`, `drivers` and `integration`: builds `dev`, checks that its three shares hold every test of `dev` once, and runs share S (`ctest --preset dev-share-S`); the `integration` share first sets `vm.compact_unevictable_allowed` to 0 with sudo and fails unless it reads 0, the setting under which its zero-fault tests' bound holds (hosted runners only; D-357); the `unit` share then runs the `root` tests with sudo and prints the 300-device test's rate, demotion and recovery figures from that run (`.github/actions/rate-figures`, D-338) | A, natively |
| `build and test (A)` | Passes only if the three `build and test (A, S)` shares passed | x86-64 |
| `release build and test (A, S)` | The same for `release`; the `unit` share then runs conformance test 26 with sudo and makes the staged install tree and the licence report | A, natively |
| `release build and test (A)` | Passes only if the three `release build and test (A, S)` shares passed | x86-64 |
| `perf (x86-64, share K of 3)` | `perf`: builds what share K's tests run (`scada-perf-share-K`), checks that every perf test is in exactly one share, and runs the tests labelled `perf-share-K`: those also labelled `perf-root` (the 300-device test's performance form, D-340; the locked memory of `scada-io`, D-355) as root, after the others | x86-64 |
| `perf (ARM64, share K of 3)` | The same, built and run natively | ARM64 |
| `perf` | Passes only if all six perf shares (three on each architecture) passed | x86-64 |
| `check` | Passes only if `check (format)`, both `check (banned, rt, share K of 2)` and every `check (tidy K of 8)` passed, the two banned and rt shares together checked every translation unit exactly once, and the eight tidy shares together linted every selected unit exactly once; prints the totals and each share's seconds | x86-64 |
| `sanitizers (P, S)` | For P `asan-ubsan` and `tsan`, S `unit`, `drivers` and `integration`: builds the preset, checks that its three shares hold every test of P once, and runs share S (`ctest --preset P-share-S`); the `unit` share of each then runs the tests labelled `root` with sudo (`ctest --preset root-P`) and gives the files they wrote under `build/P` back to the runner's user, then prints the 300-device test's rate, demotion and recovery figures from that run (D-338) | x86-64 |
| `sanitizers` | Passes only if all six sanitizer shares passed | x86-64 |
| `fuzz` | `fuzz`: builds only the fuzz targets, checks that each fuzz test's executable was built (`tools/check/fuzz_targets.py`), and runs every fuzz target for 60 s | x86-64 |
| `model check` | herd7 builds; `ctest --preset model` (conformance test 4) | x86-64 |
| `clang build (P)` | For P `clang-dev` and `clang-release`: checks that the Clang presets set only the compiler (`tools/check/clang_presets.py`), then builds the whole tree with Clang and the flags of `dev` or `release`; no tests (decision D-295) | x86-64 |
| `clang build` | Passes only if both Clang build shares passed | x86-64 |

A first job, `events`, decides whether the run tests anything, and its
scope (D-368); every other job needs it. The scope is `docs` when every path
a pull request changes is under `docs/` (`tools/check/ci_scope.py`), and
`full` otherwise: for every push to `main`, for a dispatch (unless its input
`scope` is `auto`), and for a pull request with the label `ci: full`, which
a reviewer adds to force a full run; adding it to a pull request whose run
is already full starts that run again. `events` decides with the base's copy
of `ci_scope.py`, so that a pull request does not judge itself, and a change
to that script is always `full`. It prints the scope, why, and the paths it
counted. Under `docs`, no share job and no lint share runs:
`check (format)` runs the source-only checks (the formatter, the decisions
check, the self-tests of the checks, the conformance indexes against the
contracts, and the relative links of `docs/` and every `README.md`), and
the required checks `build and test (A)`, `release build and test (A)`,
`perf`, `sanitizers`, `clang build`, `fuzz` and `model check` pass with
"docs only: not built". `check` then requires `check (format)` and the
lint shares skipped. The skipped share jobs are not required under `docs`.
The full pipeline still runs on `main` after every merge. A draft pull
request has scope `check` (D-368): the lint runs as under `full`, nothing is
built, and the required checks pass with "check only: not built"; marking
it ready runs the pipeline in full. A draft that changes only `docs/` is
`docs`. Whether a pull request is a draft is read when `events` runs, not
taken from the event, so a push and "ready for review" in the same second
build in full; if it cannot be read, the pull request counts as ready
(D-368, part C2).

The jobs that compile put the compiler cache sccache in front of the
compilers (`.github/actions/setup-build-machine`, D-368): a release binary
pinned by its SHA-256, through `CMAKE_<LANG>_COMPILER_LAUNCHER` in the
job's environment, so nothing in the CMake files changes. Its cache is kept
under the preset, the architecture and the compilers' versions. Every run
reads it; only a push to `main` saves it, one job per key, so that every
pull request reads `main`'s cache. Each such job prints its hits in a step
`Compiler cache (record)`. The pipeline's perf shares use it, one key per
share; the `measurements` workflow does not. Each key holds at most
512 MiB, so that the 15 keys stay within the repository's 10 GB of caches.

`events` must not be a required check, because it succeeds in
a run that tests nothing. The checks meant to be required are these nine
of the table: `build and test (x86-64)`, `build and test (ARM64)`,
`release build and test (x86-64)`, `release build and test (ARM64)`,
`perf`, `check`, `sanitizers`, `fuzz` and `model check`. `clang build`
joins them only if the owner makes it a required check of main, which is
the owner's setting in the repository (decision D-295). The share jobs
are not: their aggregate fails when any of them does not pass.

`build and test (A)`, `release build and test (A)`, `perf`, `check`, `sanitizers` and `clang build` run whatever their parts did, so that a failed,
cancelled or skipped part fails them, except when the whole run was
cancelled: an edit's run that the next edit replaced (#354, D-273), a
pull request's run that a push replaced, or a draft's run that
`ready_for_review` replaced. They are then skipped, not failed (D-368
part C), and the run that replaced it gives the commit its checks. Each architecture's `build and test` and `release build and test` has share jobs of its own,
so that a failure on one architecture does not fail the other's check (D-302). A skipped aggregate shows the name's
template, never the name itself, so it never takes the place of the real
check of the same commit. GitHub's own view counts a skipped required check as passed,
so read a skipped aggregate as "not run", not as a pass.

The `check` target runs in eleven further jobs, which `check` sums up
(decisions D-68, D-303). `check (format)` runs the formatter on every file,
once, and the self-tests of the lint selection and of the splits. `check
(banned, rt, share 1 of 2)` and `check (banned, rt, share 2 of 2)` run the
banned-function and the `SCADA_RT` checks, one clang-query parse per unit
for both, each on its share of every translation unit, split by the same
costs as the lint, and keep a record for `check`. `check (tidy 1 of 8)` to
`check (tidy 8 of 8)` each configure the `dev` build, work out the same
selection of translation units (on a pull request only the units it could
have affected, see "Checking"), and lint their share of it, split by the
measured cost of each unit, longest first, from `tools/check/tidy_costs.json`
(decision D-264). A selection of fewer than 40 units is not
split; share 1 lints all of it. Each share prints its number and its units,
and keeps a record of them for `check`, which fails if a share failed, timed
out, was cancelled or skipped, if a record is missing, or if a unit was
linted twice or not at all. A full lint of 165 units took 7 min 24 s of
wall time instead of 38 min 17 s (run 45023188297).

A failing command fails its check: a compiler warning, a failing test, a
finding of the `check` target, a sanitizer report or a fuzzing crash. Nothing
is skipped or allowed to fail. The perf jobs run `ctest --preset perf` in
three shares per architecture (decisions D-57, D-270 and D-303; D-57
replaces the line of D-13 that kept performance tests out of the pipeline).
Share 1 is the validation child's memory tests, share 3 the driver's
compile-memory gates and share 2 every other perf test; each
perf test carries exactly one label `perf-share-<n>`, and
`tools/check/perf_shares.py verify` fails a job if one does not. The gate
fails on a
target of reference 15.2 or contract 16 on either architecture: the
simulator rate of 50,000 updates per second (D-41), a wake-up 99th
percentile below 1 ms (D-32), the scan of 5,000 tags below 0.5 ms, the
database below 64 MB, all phase 1 processes below 1.5 GB, a queue post
below 10 us per record; and on a median of conformance test 27 more than
2.0 times its baseline in `tests/perf/baseline/<processor>.txt`, for the
calls the baseline names. The runners are shared virtual machines: the
tolerance catches a regression of a multiple, not of 10 %.

- The staged install tree of the `release` build is kept for 14 days as the
  artifacts `stage-x86-64` and `stage-ARM64` of the run.
- The licence report and the software bill of materials of the `release`
  build are kept for 14 days as the artifacts `dependency-reports-x86-64` and
  `dependency-reports-ARM64`. Both files are also printed in the job log, in
  the step "Licence report and bill of materials".
- When fuzzing fails, the failing inputs are kept as the artifact
  `fuzz-findings`.
- The tools are LLVM 18 and the GCC and CMake of the runner image; each job
  prints their versions in its step "Tool versions". `model check` also
  builds herd7 from source, at the version and commit listed in
  `third-party/dependencies.json`, and keeps the build in the Actions cache
  under that commit and the runner image.
- The workflow `measurements` (`.github/workflows/measurements.yml`) is not
  a check. Started by hand, on x86-64 and on ARM64 with `isb` and with
  `yield`, and every Monday at 03:17 UTC on x86-64 and ARM64 with `isb`, it
  runs in the `perf` build `scripts/measure-seqlock.sh`, conformance tests 2
  and 26 and the ring-gap test for 600 s each, the huge-page reads as root,
  and every `perf` test but those labelled `perf-root`, and keeps the output for 90 days as the artifacts
  `measurements-<arch>-<pause>` (decisions D-31, D-57, D-64). Its job `modbus-300`, by
  hand and every Monday at 03:47 UTC on x86-64 and ARM64, runs the 300-device test's
  performance form as root with a window of `seconds` (600 s, at least 60 s), and keeps
  its output for 30 days as `modbus-300-<arch>` (D-340). Started by hand with `latency_spread`, it runs conformance test 27
  on 10 fresh runners per architecture as well as the measurement jobs. Started by hand
  with `arena_diagnostic`, it runs only `scripts/measure-arenas.sh` with 10 runs per
  arena setting on x86-64 and ARM64, as the artifacts `arenas-<arch>`; that job cannot
  fail the run (decision D-263). The drivers' deployed setting,
  `MALLOC_ARENA_MAX=1` from `scada-drv-.service.d/environment.conf`, has one
  `perf` gate, five generation changes held change to change; the other
  `perf` gates run the drivers with the default arenas. The drop-in is a
  prefix drop-in, which needs systemd 246 or newer on the target: older
  versions ignore it without a message. The weekly run costs
  Actions minutes; to stop it, delete its `schedule` or disable the
  workflow on the Actions page.
- `release build and test (ARM64)` also checks, in `ctest --preset release`, that the
  ARM64 tag library compiles to the order of accesses the model check
  describes, and that edited copies of the sources, compiled with the
  runner's GCC, fail that check (`tests/model/README.md`).
- The nine required checks above must be marked as required in the
  protection rule of `main`. The jobs `check (format)`, `check (banned, rt,
  share K of 2)`, `check (tidy K of 8)`, the perf shares, the sanitizer shares and the build and
  test shares need not be: their aggregate fails when any of them does not
  pass. Since D-284, the required `sanitizers (asan-ubsan)` and `sanitizers
  (tsan)` are replaced by `sanitizers`. Since D-302 the four `build and test`
  checks keep their names as aggregates, so the rule does not change for
  them.
  GitHub cannot read this from the repository; it is a repository setting.

## Build order

The build follows the phases in section 18 of the reference document. Phases 0
to 2 are built one issue at a time, because everything else depends on them.
From phase 3, parts that depend only on frozen contracts can be built in
parallel.

## First steps

1. Review and merge the pull request that adds this starting set.
2. Protect the `main` branch: require passing checks and one review.
3. Start with issue #2 (P0-01).

The phase 0 and 1 issues (#2 to #21) already exist on GitHub. Do not run
`scripts/create-issues.sh` on this repository again, or they will be
duplicated; the script is kept for creating later phases' issues the same way.
