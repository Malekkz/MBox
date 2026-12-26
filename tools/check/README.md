# check

The `check` build target (coding standard, section 13): it runs the formatter,
the linter, the banned-function check and the `SCADA_RT` check over all C++
sources, and the decisions check over `docs/decisions/`, and fails on any
finding. Given a base revision, clang-tidy lints
only the translation units a change could have affected; see "Linting only
what changed".

## What it does

| Check | Tool | Rules | Reported as |
| --- | --- | --- | --- |
| `format` | clang-format | `.clang-format` | `-Wclang-format-violations` |
| `tidy` | clang-tidy | `.clang-tidy`; every finding is an error | the clang-tidy check name |
| `banned` | clang-query | Coding standard, section 12 | `scada-banned` |
| `banned` | text scan | Coding standard, section 9: who includes `scada/common/shared_memory.h` | `scada-shared-memory` |
| `banned` | text scan | The kernel's interface headers: an include of `<linux/…>` only for a header `third-party/system-interfaces.json` lists | `scada-system-interface` |
| `rt` | clang-query | Deny-list for `SCADA_RT` functions | `scada-rt` |
| `decisions` | Python only | The decisions log, one file per decision (D-352): see "The decisions check" | the file and the rule |

- It checks every `.h`, `.hpp`, `.cpp`, `.cc` and `.cxx` file under `libs/`,
  `services/`, `tools/` and `tests/`, except the fixtures of its own tests
  and the deliberate bugs in `tests/sanitizer-fixtures/`.
- With `banned`, every file checked, headers too, is scanned for an include
  of `scada/common/shared_memory.h` outside `libs/scada-tag/` and
  `libs/scada-io/src/sim_state.cpp` (D-309). No suppression lifts it.
- With `banned`, every file checked, headers too, is scanned for an include
  of a kernel interface header, `<linux/…>`, that
  `third-party/system-interfaces.json` does not list (D-345). Such a header
  is a system interface under `GPL-2.0 WITH Linux-syscall-note`, shown in
  the licence report. No suppression lifts it; a list that cannot be read
  stops the check.
- `tidy`, `banned` and `rt` use the compile commands of the build directory.
  A source file that is not part of the build, or does not compile with
  Clang, fails the check. Headers are checked through the files that include
  them.
- `rt` reports, inside a function marked `SCADA_RT` or a lambda in it:
  `new`, `delete`, the C allocation functions, `std::make_unique`,
  `std::make_shared`, `std::allocate_shared`, C stream output such as
  `printf`, locking a standard mutex, constructing a standard lock object, and
  `pthread_mutex_lock`.
- `rt` also reports an override of a `SCADA_RT` member function that does
  not repeat `SCADA_RT`: the attribute is not inherited, so a protocol's
  `encode`, `frame_state` and `decode` must each carry it (driver interface
  contract 2.2). It covers `final`, overrides in class templates and every
  level below a class that repeated it. It compares an override with the
  function it overrides directly: a leaf below a class that did not repeat
  `SCADA_RT` is not reported, but that class is, so the chain is caught.
- `rt` finds direct calls only. It does not follow calls into other
  functions, and it does not yet know blocking calls, system calls or C++
  stream output (D-9 in `docs/decisions/`; one file per decision, format
  in `docs/decisions.md`).
- It does not change any file. To apply the layout, run
  `clang-format -i <file>`.

## Linting only what changed

`format` always checks every file, and `banned` and `rt` every translation
unit. `tidy` lints every
translation unit unless a base revision is given, with the CMake option
`SCADA_CHECK_TIDY_BASE` or the script's `--tidy-base`. Then it lints
(`lint_selection.py`, decision D-67):

- every changed translation unit, and every unit whose dependencies contain
  a changed file. The dependencies are the compiler's own output: the
  unit's compile command from `compile_commands.json` with `-M` instead of
  its output options. A header included through other headers counts.
- everything, when one of the files of `FULL_LINT_PATTERNS` changed
  (`.clang-tidy`, `CMakeLists.txt`, `*.cmake`, the presets, `cmake/`,
  `third-party/`, `.github/workflows/`, `.github/actions/`, `tools/check/`,
  `*.in`), when a header was deleted or renamed (its former dependents are
  not in the dependencies after the change), and when the changes or the
  dependencies cannot be worked out: no merge base, a shallow clone, a unit
  that does not preprocess, any error of the selection.

Changed means: between the merge base of the revision and `HEAD`, and the
work tree, untracked files included. The first line of the `tidy` output
names the mode, the reason and the number of units, then the units linted:

```
check: tidy: changed files (3 files changed since the merge base 4c22719a1b2c of origin/main and HEAD): 2 of 165 translation units
check: tidy: everything (tools/check/scada_check.py changed, which sets the rules): 165 of 165 translation units
```

The pipeline sets the option on a pull request only. A push to `main` and a
manual run lint everything.

## Splitting the lint across jobs

The pipeline lints with clang-tidy in eight parallel jobs, the shares, so
that a full lint fits in its time (decisions D-68, D-303). Each share runs the
`check` target configured with

```
cmake --preset dev -DSCADA_CHECK_ONLY=tidy -DSCADA_CHECK_TIDY_SHARE=2/4 \
    -DSCADA_CHECK_TIDY_RECORD=record-2.json
```

which is `scada_check.py --only tidy --tidy-share 2/4 --tidy-record
record-2.json`. The share works out the selection as above and splits it by
the measured cost of each unit (`lint_shares.py`, decision D-264):
- the cost of a unit is the seconds clang-tidy took on it, from
  `tools/check/tidy_costs.json`; a unit not in the file costs the median of
  the file;
- the units go longest first, each to the share with the least cost so far,
  ties to the lower share, and units of one cost in the order of their path
  relative to the source directory. All shares work out the same split.

A selection of fewer than 40 units
(`SPLIT_FROM`, `--tidy-split-from`) is not split: share 1 lints all of it,
the others lint nothing. The output names the share, its predicted cost and
its units:

```
check: tidy: everything (no base revision given): 600 of 600 translation units
check: tidy: share 2 of 8 (by measured cost, longest first): 76 of 600 selected translation units, predicted 2757 s of clang-tidy
check: tidy: share 2: libs/scada-common/fuzz/journal_stream_fuzz.cpp
```

A share runs no other check: `--tidy-share` with `format`, `banned` or `rt`
is refused, so that those run in their own jobs.

The record holds the selection, the share and the units it linted, the
seconds clang-tidy took on each and the share's predicted seconds, and
whether it found anything. `lint_shares.py verify <records>` passes only if
there is a clean record for every share 1 to N, all of the same selection,
and each share linted exactly its part, so that every selected unit was
linted once. An example from an older tree, of 551 units in six shares:

```
check: tidy: 551 translation units in 6 shares: 91 + 92 + 92 + 92 + 92 + 92 = 551, each linted exactly once, no findings
check: tidy: share 1: 91 units, 6077 s of clang-tidy, predicted 2702 s, 2.25 of predicted
...
check: tidy: share 6: 92 units, 5764 s of clang-tidy, predicted 2703 s, 2.13 of predicted
```

These are the figures of PR 341's own full lint. The cost file was measured
on a faster machine, so every share took more than predicted: 1.29 to
2.25 times, 1.71 for the whole lint. No share was more than half away from
1.71, so no stale line. The shares took 16.0 to 26.2 minutes.

It then gives each share's seconds of clang-tidy against the seconds the
cost file predicted. A share whose ratio differs from the whole lint's by
more than half (`STALE_FRACTION`) adds a line saying that the cost file may
be stale. The runners differ in speed by up to 1.65 times, so refresh the
file only when such a line repeats over two or three full lints, or after
large units are added or split (decision D-264):

```
python3 tools/check/lint_shares.py costs tools/check/tidy_costs.json <the records of a full lint>
```

The file in the tree holds the seconds of a full lint of `main` at
04f2a4c5 run on one machine of 4 processors, in three shares one after the
other (decision D-303). Only the costs relative to one another matter to
the split; the pipeline's runners take longer than the file says.

The records of every share are kept for 7 days as the artifacts
`tidy-share-<K>` of the pipeline run; a full lint is one on a pull request
that changes a build file, `.clang-tidy` or `tools/check`, or on a push to
`main`.

## Splitting the banned and SCADA_RT checks across jobs

The pipeline runs `banned` and `rt` in two jobs too (decision D-303). They
check every translation unit, not a selection; one clang-query run per unit
serves both, and the parse of the unit is most of its time, as it is of
clang-tidy's. So the units are split by the same cost file, the same way:

```
cmake --preset dev -DSCADA_CHECK_ONLY="banned;rt" \
    -DSCADA_CHECK_QUERY_SHARE=1/2 -DSCADA_CHECK_QUERY_RECORD=query-1.json
```

which is `scada_check.py --only banned --only rt --query-share 1/2
--query-record query-1.json`. `--query-share` needs both checks and no
other: one of them alone would pay for a second parse of every unit. The
output names the share and its units:

```
check: banned, rt: share 1 of 2 (by the measured clang-tidy cost of each unit, longest first): 301 of 600 translation units, weighted at 11028 s of clang-tidy
check: banned, rt: share 1: libs/scada-common/fuzz/json_strings_fuzz.cpp
```

A finding in a header is reported by every share with a unit that includes
it; each unit is parsed by one share. The record is the lint's, with the
check `banned-rt` and the checks it ran. `lint_shares.py verify --check
banned-rt <records>` passes only if every share 1 to N wrote a clean record,
each ran both checks, and together they checked every unit exactly once. It
prints each share's seconds of clang-query and the clang-tidy seconds its
units weigh; it says nothing of a stale file, as the costs are not
clang-query's. `lint_shares.py costs` refuses these records. They are kept
for 7 days as the artifacts `query-share-<K>`.

Without these options, the `check` target is one run of all checks, and
clang-tidy lints all of its units.

## The decisions check

`decisions_check.py`, `--only decisions` (D-352). It reads
`docs/decisions/`, `docs/decisions.md` and the repository's files, and
reports:

1. a file not named `D-<number>.md` (no leading zero), or without exactly one
   heading `## D-<number>: ` of that number outside fenced code;
2. a missing field: `Date:` (ISO), `Phase / issue:`, `Status:` beginning with
   `accepted`, `proposed`, `approved`, `decided`, `deferred`, `ruled` or
   `superseded`, `Context:`, `Decision:`, `Consequences:` (also bold, as a list
   item, or with a qualifier before the colon, "Decision (by the owner):");
3. an entry left in `docs/decisions.md`, or a line there that looks like a
   decision heading but is malformed (`## D-<number> - title`);
4. a `D-<number>` cited anywhere (but `third-party/` and this check's
   fixtures) that has no file and is not in the table "Reserved numbers" of
   `docs/decisions.md`, and a reserved number that has a file;
5. a supersession or amendment stated on one side only;
- in `docs/decisions.md` and in a decision file, a code fence left open: it
  would hide every entry after it. A fence closes only with a line of the
  character that opened it, at least as many (a ``` line inside ~~~ is text);
6. with `--decisions-base` (CMake `SCADA_CHECK_DECISIONS_BASE`), a file of that
   revision deleted or renamed. The pipeline gives the base of a pull request,
   or the commit before a push.

`decisions_known.json` lists what the log held when it was split and breaks
rule 2, 4 or 5; an entry is not edited to pass. An exception that no longer
applies is reported, so the list only shrinks. A new entry is written in its
own file; a branch that still adds it to `docs/decisions.md` moves it with
`python3 tools/decisions/split_decisions.py split`.

## Suppressing a finding

Only on the line of the finding, naming the check and giving a reason (coding
standard, section 14):

```cpp
std::memcpy(target.data(), source.data(), size);  // NOLINT(scada-banned): reviewed helper, sizes checked above
```

`// NOLINTNEXTLINE(scada-banned): reason` on the line before also works.
`banned` and `rt` ignore a `NOLINT` that does not name them.

One expression is exempt without a suppression: the `new` inside
GoogleTest's macro `GTEST_TEST_`, which `TEST` and `TEST_F` expand to in
every test file. A `new` in a test body is still reported.

## How to run it

Needs Python 3.8 or newer and clang-format, clang-tidy and clang-query 18 or
newer. CMake looks for them on `PATH`; set `SCADA_CLANG_FORMAT`,
`SCADA_CLANG_TIDY` or `SCADA_CLANG_QUERY` to use another path.

```
cmake --preset dev
cmake --build --preset dev --target check
```

The script can also be run on single files or with single checks:

```
python3 tools/check/scada_check.py --help
python3 tools/check/scada_check.py --source-dir . --build-dir build/dev \
    --clang-format clang-format --only format libs/scada-hello/src/hello.cpp
```

Exit status: 0 no findings, 1 findings, 2 the checks could not run.

## Changing the rules

- Layout: `.clang-format`. Lint checks and naming: `.clang-tidy`. A disabled
  clang-tidy check needs a one-line reason there and an entry in
  `docs/decisions/` (one file per decision; format in
  `docs/decisions.md`).
- Banned list and `SCADA_RT` deny-list: `BANNED_RULES` and `RT_RULES` in
  `scada_check.py`. Add a line to a fixture in `tests/fixtures/` for every new
  rule.

## How to test it

```
ctest --preset dev -R scada-check-test
```

The test runs the script on the files in `tests/fixtures/`, which break the
rules on purpose. It takes about 15 s, most of it in clang-tidy.

```
ctest --preset dev -R scada-check-decisions-test
```

The self-test of the decisions check and of the split
(`tests/decisions_test.py`): a made-up log in a temporary directory for each
rule, failing on the fault and passing without it, each kind of known
exception refused once it no longer applies, and the split's idempotence and
byte-exact `verify`. Under a second.

```
ctest --preset dev -R scada-check-selection-test
```

The self-test of the selection: a small project in a temporary directory,
its dependencies from the build's C++ compiler, and a git repository. It
covers a changed source file, a header with two dependents, a header
included through another header, a changed `.clang-tidy`, a deleted header,
documents only, the errors that lint everything, and a fault planted in a
header that fails an unchanged unit including it. It also runs the shares of
`--tidy-share` on that project: each unit once, a fault planted in a unit of
the last share, a missing share, a small selection that is not split, and
the options that are refused. About 12 s.

```
ctest --preset dev -R scada-check-shares-test
```

The self-test of the split: complete and deterministic for 0 to 59 units
and 1 to 8 shares, also when the number of units is not a multiple of the
shares or smaller than it; and the same for the translation units of the
source tree, found as the `check` target finds them, for 1 to 12 shares. It also
checks that `lint_shares.py verify` refuses a missing, doubled, unclean or
short share and records of different selections. Under 1 s.

## Perf shares

The perf gate runs in three shares per architecture (decisions D-270 and D-303). Every
perf test carries exactly one label `perf-share-<n>`: `scada_add_test`
gives it from `PERF_SHARE` (2 if not given), and `scada_perf_share` gives it
to a perf test registered by hand. The target `scada-perf-share-<n>` builds
what that share's tests run. Before its tests, each job runs:

```
python3 tools/check/perf_shares.py verify --build-dir build/perf --shares 3
```

It fails if a perf test has no share label or two, if a share label is
outside 1 to 3 or is on a test that is not `perf`, or if a share selects no
test. `perf_shares.py list --build-dir build/perf` prints every perf test
with its share. Its self-test is `scada-check-perf-shares-test`.

## Pipeline scope and documentation links

The pipeline's job `events` decides each run's scope (decision D-368):

```
python3 tools/check/ci_scope.py --event pull_request --base <base sha> --head <head sha> --labels '["..."]'
```

It prints `scope=docs` when every path of `git diff --name-only --no-renames
<base>...<head>` is under `docs/`, `scope=check` for a draft pull request
(`--draft true`) that changes anything else, and `scope=full` otherwise,
for any event but a pull request (a dispatch with `--requested auto`
excepted), for the label `ci: full`, and when the diff cannot be read or
names no path. Its
self-test is `scada-check-ci-scope-test`.

`check (format)` runs, in both scopes:

```
python3 tools/check/doc_links.py --source-dir .
```

It fails on a relative Markdown link under `docs/` or in any `README.md`
(not `third-party/`) to a file that does not exist, out of the repository,
or to a `#anchor` that no heading of the file gives, by GitHub's rule for
anchors. Links with a scheme, fenced blocks and inline code are not checked.
Its self-test is `scada-check-doc-links-test`.

`check (format)` also runs, in both scopes (#581 part C, D-368):

```
python3 tools/check/contract_versions.py --source-dir .
```

Each contract with a directory `docs/contracts/changes/<contract>/` keeps
one file there per version, `<major>.<minor>[.<patch>].md`, with a
`Date: YYYY-MM-DD` line. It fails when the header's `Contract version` is
not the newest file that is not withdrawn (`Status: withdrawn (never
published)`); when a file is not named as a version or has no date; when a
version is missing (minors run on by one from 0.1 or N.0, a new major
starts at .0 after the one before, a patch x.y.z needs x.y and x.y.(z-1));
and when a row of "Reserved versions" in `docs/contracts/README.md` names a
version that already has its file, is not above its contract's header, or
names no such contract. Its self-test is
`scada-check-contract-versions-test`.

## Clang presets

The pipeline builds the whole tree with Clang through the presets
`clang-dev` and `clang-release` (decision D-295). They are `dev` and
`release` with another compiler, nothing else. Before the build, each
`clang build` job runs:

```
python3 tools/check/clang_presets.py verify --presets CMakePresets.json
```

It fails if there is no `clang-*` configure preset, or if `clang-<P>`
inherits anything but exactly `<P>` (`clang-dev` inherits `dev`), has a key other
than `name`, `displayName`, `description`, `inherits` and `cacheVariables`,
sets a cache variable other than `CMAKE_C_COMPILER` and `CMAKE_CXX_COMPILER`,
or names a compiler other than `clang++` (`clang`). Each needs a build
preset of the same name that builds every target. Its self-test is
`scada-check-clang-presets-test`.
