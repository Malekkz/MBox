# libscada-conf

Validation of the configuration tree, as the configuration schemas contract
defines it (`docs/contracts/config-schemas.md`, issue #100, P2-03). It is
built in slices; this README lists what each part does now.

## What it does

- Collects diagnostics (errors `CF-<n>`, warnings `CW-<n>`) with their file,
  line and column, in the order of contract section 1.4, keeping the first
  1,000 of each and a count (section 1.3). Every message, path and note is
  made printable when it is added (D-110): text of a file that holds a line
  break, a terminal escape or a character that reorders text is shown as
  visible escapes (`\n`, `\x1B`, `\u202E`), and cut at 1,024 bytes. A key or
  value quoted in a message has its `\` and `"` escaped (`quote_text`).
- Stage 1 of validation (section 1.4): reads a tree without following links
  and without opening anything outside its root, and refuses paths the
  contract does not list (CF-101), a missing `system.yaml` (CF-103) and files
  or trees over their size limits (CF-113). The scan expects a tree that
  nobody writes while it runs, as `scada-conf` validates a staging copy: an
  entry that vanishes or changes during the scan is an I/O error of the scan,
  not a diagnostic.
- Stage 2: parses every YAML file of the tree with the project's own parser
  of the YAML subset of section 1.1 (below) into a `Document` (below) that
  keeps each scalar's text, its quoting style, and its file, line and column.
  Structured text is not available in this version: every `control/*.st` file
  is CF-920 at 1:1, "structured text is not available in this version"
  (contract 9.3).

- Stage 3: types every scalar by the schema of its key (contract 1.2),
  keeping the types in a `ScalarTypes` table beside each Document (one byte
  per node, `include/scada/conf/types.h`, D-111), and
  checks each file against its JSON Schema file under `schemas/` (Annex C),
  with CF-2xx codes; also CF-102 (a file name and its name key), CF-111 for
  keys equal once typed, CF-211 (`format`) and the conditional
  `time.sync.servers` of section 3, the keys an object requires or refuses
  by the value of another key (a channel's type, a tag's, an alarm's, an
  `io` template's protocol, which takes no `read`; `rules.h`, D-108, D-388),
  CF-212 for a logging policy named `none` (D-390), and CF-517 for an explicit integer `value_type` within
  one point object. Validation checks one document node at most 21 times with the
  built-in schemas; a schema set that could pass 64 (nested `oneOf` or
  `allOf`) does not compile (D-107). Stage 3 checks every file that parsed,
  also when another did not. Measured (release build, x86-64, the lead's
  delta check of #132): `validate_tree` on 983,079 nodes in 1.49 s, on
  3.93 million nodes in 5.89 s, about 30 % slower than before the rules of
  stage 3; stage 5 will add a walk of its own.

Every file type has its schema: `system`, `areas`, `enums`, `logging`,
`tasks`, `tags`, `outputs`, `alarms`, `program`, and for templates and
channels the framework keys (`template`, `channel`) composed with their
protocol's schema (`modbus`, Annex A; `io`, Annex B), with the shared
`common` and `point` definitions. A channel file is checked against the
schema of its protocol directory, a template against that of its
`protocol` key; a template whose protocol this version does not know is
checked against the framework keys alone. Maps that merging completes (a
point in `defaults` or `overrides`, an address, every map of a point) are
not refused at stage 3 for a key they lack; each takes `replace: true`.

Expressions (contract 5.6) are parsed at stage 3 by `parse_expression`
(`include/scada/conf/expression.h`): run-time expressions (`expr`,
`suppress_when`, interlock `condition`) and configuration expressions
(`when`, addresses and scaling, `repeat` ranges), each with its own syntax
codes (CF-520, CF-526, CF-528, CF-529). A plain expression that YAML cut
at a comment (" #") is warning CW-530: the parser marks such a scalar
(`Document::comment_follows`, D-371). Stage 5 warns CW-531 for a
subtraction written with no space, or a literal word, whose text names an
existing tag (`ps1.pump-2`, `true`).

Stage 4 runs when stages 1 to 3 found no error: `expand_tree`
(`include/scada/conf/expand.h`, D-114) expands every device instance in the
merge order of contract 4.5 into one `Document` of the expanded channels,
devices and points, each value with the file and line it came from. An
error that a template's line causes is at the instance, with a note
`from template <file>:<line>:<column>`; a template's own faults are at the
template, once, whether or not an instance uses it. `validate_and_expand` gives the
report and the expanded tree, which the expanded files of contract 13.3 are
written from (#102). Expansion is linear in the points but for a lookup by
name: an instance of 65,536 points, made by one `repeat`, and the refusal of
one of 65,537 took 736 ms together (release build, x86-64,
`Expand.ThePointLimit`).

The expanded tree is held to the limits of a tree (contract 1.3, D-114):
4,000,000 nodes and 256 MiB of text (CF-113), and `limits.max_tags`
(CF-1001), each on a running total; passing one stops the expansion. The
nodes and tags are checked after every device, the text after every
point. Each device is written into the document as soon as it is
finished and then dropped. What an instance makes before step 4, and the
defaults merged under its points before step 5, count toward the node
limit, so memory is bounded by the limit, not by the tree's instances.
Every point made, written or generated, and every `repeat` value evaluated
count toward a work budget of 4,000,000, so instances times template
points is at most 4,000,000, whatever `only`, `disable` or `when` keep.
An expression is parsed once for all its evaluations and typed again only
when a name it reads changes type. Expressions have a budget of their
own, 128,000,000 nodes (32 times the node limit): every evaluation counts
its nodes, a reference to a parameter also the size of its value, and
every parse and typing its nodes. The diagnostics kept are at
most 2,000, past which an error is counted only.

The bound, measured on the worst accepted trees (release build, x86-64,
the whole of `validate_and_expand`):
- memory: a peak of 838 MiB (about 858,000 KiB as `ru_maxrss` reports
  it; D-114, revised) for one instance of 62,000 points, each with an
  alarm `expr` of 4,056 bytes and 36 `invalid_values` (252
  MiB of text, 3,844,027 nodes); 670 MB for 5 `repeat` blocks of 65,536
  points whose `when` is false; 641 MB for one instance of 3,997,723
  nodes;
- time: about 12.8 s for the worst tree of expressions within their
  budget (additions and uncached parses take about 96 ns a node), 10.7 s
  for 61 instances of a template of 65,536 written points that each keep
  one (`only`), just under the work budget. These are the expansion's;
  the matching budgets of stage 5 add their own, each at its worst: about
  7 s for run-time patterns (D-117), 1.2 s for health rules' `applies_to`
  names (CF-311, D-116) and 1.4 s for their points (CF-612 and CF-617,
  D-120, D-204).
  A budget that runs out is CF-113, and the tree is refused.

A tree past a limit is refused within that: a `when` of 400 terms over
65,536 values in 30 instances in 5.2 s (it took 729 s when every
evaluation parsed its text again), 100 instances of a 65,536-point
`repeat` at the node limit, 20,000 instances whose expressions fail at
18 MB, as 100 errors that each name the other instances.

Stage 5 runs when stage 4 found no error. On each merged point of the
expanded tree (`src/merged_points.cpp`, D-115) it checks the keys that
merging had to complete (CF-202), a value type that cannot hold its raw
type (CF-504, the pairs that contract 4.7 decides), the range of an integer
scaling (CF-516) and an integer value type with a scaling that is not
integer (CF-517, for every protocol). Each value computed from a
configuration expression (`register: "r * 65536"`, the ends of
`read.ranges`, a `health` rule's field) is checked by
`SchemaSet::check_value` against its key's rules in the protocol's schema,
as stage 3 checks a value written there (CF-204 and the key's other rules),
and a computed bit field as a whole (lo <= hi); a point with a wrong
computed value gets no further check. One cause at many instances is one
error that names the others, as in stage 4. About 2 µs a computed value:
393,216 take 0.55 s (D-115). It also checks what needs no point tags (`check_references`,
`include/scada/conf/references.h`, D-113):
- names that must exist (CF-310): templates and `extends`, a template's
  protocol, areas, logging policies and aggregate tiers, enumerations (of
  the template's chain or `enums.yaml`), tasks, programs, interlocks,
  outputs, alarm priorities and classes;
- names given twice: channels, devices and interlocks (CF-303), and the tags
  of tag files and interlocks (CF-301, CF-302); one interlock given twice is
  CF-303 alone (D-373);
- the Modbus channel rules of Annex A.1 (CF-622);
- the types of a template's configuration expressions, over the names of
  its chain upward (CF-410; CF-523 for the type of a `for` value), and a
  name in an expression of a device without template (CF-410). A name the
  chain upward lacks may come from a child, and is checked at the instance
  (#103).

Stage 5 also builds the tags of the expanded tree by name, with their value
types (`src/tag_names.cpp`, D-116): point and bit tags, the tags of tag files,
interlocks, and the generated tags of section 12.5. The tags of a device
(`sys.dev.*`) and a channel (`sys.drv.*`) are found from their names and the
signal tables of driver interface contract 11.1, not stored one by one. It
gives CF-301 for a user's name in `sys` (a tag, a device, an output, an
expression alarm), CF-302 for a name given twice, generated names included,
CF-403 for a generated name over 127 bytes and CF-1001 when the tags,
generated tags included, pass `limits.max_tags`. It checks every reference
to a tag outside an expression (outputs, the local panel, alarms wherever
they stand, programs: CF-310, and CF-312 for a `limit` or `setpoint` that
is not a number), every point a device's rules name, `applies_to` included
(CF-310, CF-311), and each point's poll group, given or the default
`normal` (CF-604). Errors on the expanded tree are grouped as in stage 4.
Owner names are #101's and are not used.

Stage 5 then checks every run-time expression against those tags
(`src/runtime_expressions.cpp`, D-117): virtual tags, alarm expressions,
`suppress_when` and interlock conditions. Virtual tags are typed first, in
the order their inputs need, and their derived types enter the tags before
any later check reads them. It gives CF-310 for a name that is no tag,
CF-311 for a pattern that matches none, CF-521 for an ambiguous `.quality`
or `.age`, CF-522 for a STRING tag, CF-523 for a type that does not fit or
a result that must be BOOL, CF-524 for a time function's window out of its
task's range, CF-525 for virtual tags that form a cycle and CF-527 for a
given `value_type` that is not the derived one. Matching patterns against the
tags has a work budget of 1e10 units, 32 per name visited and 1 per step
of the matcher (`ExpandLimits::run_time_pattern_work`): past it the tree
is refused with CF-113. The worst accepted tree takes about 14.4 s in
release on x86-64 (D-117).

Last, stage 5 checks the keys of the tags, logging and alarms
(`src/tag_rules.cpp`, D-119): CF-505 for a percentage deadband a tag
writes in its own alarm or `logging`, without `range`; CF-506 to CF-509
for the retain keys, with warning CW-510 for each `retain_max_age` until
#89, and warning CW-511 for each on a unit with `time.sync.mode: none`
(D-378); CF-801 for aggregate tiers out of order; CF-802 and CF-803 for logging settings; CF-811 for an alarm list
given in two files; CF-812 for an alarm id given twice on a tag; CF-813 for
limits out of order; CF-814 and CF-815 for alarms on STRING and BOOL tags;
warning CW-805 for a logging `interval` shorter than the tag's refresh, its
poll group's (none for an `io` line) or its task's period (D-123, D-125);
warning CW-804 for more than 32 retention classes (D-125).

Then stage 5 checks the keys of each device's points that need no
protocol's address rules (`src/point_rules.cpp`, D-120): CF-611 for a read
point's `max_age`, given or 3 periods of its poll group, below
`update_period`; CF-612 for a companion or a health point in another poll
group or not read; CF-613 for a read Modbus double point of a field or an
integer without `states`; CF-614 for `poll_group`, `alarms` or `logging`
that a `wo` point or its override gives (not `defaults`, `none` or `[]`);
CF-616 for an identity check on a `wo` point; CF-617 once per device when
more than 16 health rules apply to one point (0.13, D-204); CF-618 for a device that uses
a bit or a field anywhere without `bit_order`, once per device; CF-619 for
an `rw` or `wo` point without `storage`; CF-640 for `keep_last` on a read
point that gives no `max_age`. Each health rule's `applies_to` is resolved
in full, each distinct pattern once per device and only against the
points that start with its literal prefix, and the patterns share a
budget of matching work (D-120, D-204), used by CF-612 and CF-617 alike;
no pattern is matched after a device's first CF-617.

Then stage 5 checks the Modbus addresses of each channel
(`src/modbus_rules.cpp`, D-122), with registers taken after the device's
`address_base`: CF-603 for an address that is not valid for Modbus (a
register outside 0 to 65,535, a value that runs past it, a bit key or a
type other than `bool` on a coil or discrete input, a field wider than its
raw type, a read range outside the table); CF-602 for two points of one
device that read one register as whole values or write a bit in common;
CF-601 for two devices of one channel whose registers meet; CF-610 for a
`side_effect` or `exclusive` range read in two poll groups, read by an
identity check or written, for a `no_read` range read by a point or an
identity check (D-374, with a parity test against the framework's
planner), and for any range overlapping a range of another kind; CF-615
for a function a point needs that `functions` excludes, with no
substitution; warning CW-607 for an `idle_timeout` shorter than the
device's slowest poll or `backoff_max`, with no `keepalive`. The warnings
that need the block plan (CW-606, CW-608, CW-609) are the Modbus check
mode's (#104, D-366).

Then stage 5 checks the channels (`src/channel_rules.cpp`, D-123): CF-605
for a channel with more devices than `limits.max_devices_per_channel`;
CF-620 for two Modbus `rtu` channels on one `device` path, compared as
written; warning CW-621 for two Modbus `tcp` or `rtu_over_tcp` channels to
one host and port, the host compared as an address.

Then stage 5 checks the outputs and areas (`src/output_rules.cpp`,
D-124; review by a person): CF-702 and CF-703 for targets; CF-708 for a
shape no write carries; CF-709 to CF-711 for the keys an output needs (an
empty interlock list is accepted without a warning, D-365); CF-705 for a
dangerous target, CF-706 and CF-714 for `refresh`, CF-707 for an on-only
output, CF-713 for a value that does not fit the target or survive its
scaling (`src/output_values.cpp`), CF-715 for feedback, CF-719, CF-720,
CF-722 and CF-723 for safe states and fail-safe keys, written or by
default; CF-718 and warning CW-701 for areas; warning
CW-721 for a switching output that holds on control loss; warning CW-725
for a pulse or trigger on scada-io that leaves out `on_shutdown` or
`on_control_loss`, so holds by default (D-367). D-124 lists the rules (a)
to (k), fail-safe and owner-decided.

Then stage 5 checks the control tasks (`src/task_rules.cpp`, D-125):
CF-901 and CF-902 for a program's task; CF-906 for a priority not below
the I/O scan's; warning CW-903 for a program's source or an interlock's
condition whose slowest input is polled more slowly than its task runs (not
for a virtual tag); CF-904 for an `rt_required` task that reads a tag a protocol
driver owns, directly or through virtual tags; CF-905 for an internal tag
written by two tasks or by a task other than its own; CF-917 for an output
whose `task` is not the task of the program that drives it (D-373);
CF-310 for an internal tag no program writes and an output no program
drives that name no task, in a tree whose `control/tasks.yaml` has no
`normal` (D-374).

Stage 6 builds the tag set of a tree that stages 1 to 5 accept
(`src/tag_set_builder.cpp`, contract section 12, D-161; slice 101a of
#101): the processes of 12.2 with their service users' uids, the owners and
queues of 12.3 with the short names C() and T() (`src/short_names.cpp`),
the tags of the tree of 12.4 and the generated tags of 12.5 (D-163), each
with its owner, type and flags, and the map of generated names of 12.3
(`BuiltTagSet::names`). Every tag stage 5 collected is in the tag set, or
validation fails with INTERNAL, a defect. It gives CF-1002 to CF-1010
and CF-1014 at the line of 10.10, then CF-1011 for a refusal of
`scada::tag::validate`, and `config_hash` from `scada::tag::config_hash`.
The uids come from a `Users` the caller chooses: a unit's
(`SystemUidLookup`, or `FixedUidLookup` in tests), or none
(`Users::offline()`), which gives placeholder uids and no hash. A failed
lookup of the user database fails the validation; a user that is not there
is CF-1005.

Stage 7, its first part (#102, D-192): for a tree that stages 1 to 6
accept, the expanded file of contract 13.3 of each process that loads one,
`io` and `drv-<protocol>` for each protocol with a channel
(`ExpandedConfig`, `include/scada/conf/expanded_config.h`,
`src/expanded_files.cpp`): the channels of the protocol as stage 4 expanded
them and the outputs whose target is a point of one of them, every node
with its text, style, type, file, line, column and device instance, and
each output's fail-safe actions and fail-safe retry from
`fail_safe_actions`, the one place that resolves them, an entry per output
with its name, and its area's authority (`local_blocks_auto` and the
local panel, resolved, an entry per output); the sources of the process's
command queues, from the tag set's queues; and the process's settings of
system.yaml
(`process_settings`: the generation change limit, its own
`control_attach_grace`, `realtime.cpus`, and for `io` its
`io_priority`), each as written or by its default from
`include/scada/conf/defaults.h`, the one list of the contract's defaults. For
`io` they also hold `scan_period`, computed: the shortest period of the
tree's control tasks, capped at 100 ms, and 10 ms without a task (D-317). `Validation::expanded_files` holds their texts, and
`Validation::config_id` the tree's `config_id` (12.8, `config_id.h`). A
file over the limits of 13.3 is CF-1016 at system.yaml.

The rest of stage 7 is a step of its own (`check_run.h`, D-203):
`run_checks` runs each protocol's check mode on its expanded file with a
`CheckRunner` and reads its output (`check_output.h`, the line form of
13.1) as outside input. A check's diagnostics reach the report at the
places they name. A check that could not run, crashed, passed a limit,
exited 2 or broke the line form is CF-1012. A driver that is not installed
is CW-1013 offline and CF-1012 on the unit. Each check has a build, the
SHA-256 of the driver executable's bytes (`executable_build`), read from the
descriptor the check runs from (opened `O_NOFOLLOW`, run with `execveat`),
so the build is that of the file that ran; `ProcessCheckRunner::builds()`
gives them by protocol for meta.json's `checked`. A link, a FIFO or any
other file that is not a regular file in the driver's place, a driver over
256 MiB, or a driver changed during its check, is CF-1012. The build covers
the executable only, not the libraries it loads; drivers must be installed
as regular files, not links. `ProcessCheckRunner` runs each
check as a child dropped to `scada-check` (libscada-confchild), with the
limits of `check_limits()`: 13.1's, fixed by the build (no data limit
under a sanitizer; `RLIMIT_FSIZE` 0 in every build). One child runs at a
time on the host, under the host lock of libscada-confchild; one that
cannot take it in 60 s is CF-1012 "another check is running". The
expanded file is written to `check/` (mode 2750, root, group
`scada-check`, set before each check) under a name of its own per check,
`<process>.<boot id>.<pid>.<n>.json`, mode 0400, given to the child
read-only as descriptor 3, and removed when the check ends, however it
ends; under the host lock, the files of runs that are gone are removed
first. `ProcessCheckRunner::create` refuses, once, a caller that is not
root unless the setup allows a test build, and makes `/run/scada` as root
if it is missing. `allow_test_build` is set by the tests, and by the
`scada-conf` executable only from a compile-time constant that a release
build cannot turn on, never from an option, an environment variable or a
file (D-203). A CF-1012
for a check that started ends with "; its standard error is in the log"
(`last_errors()` gives it to the caller to log).

The expanded file is one strings-only JSON object (D-192 gives the
encoding). The writer stops at the size limit as it writes.
`load_expanded_config` reads it as a whole or refuses it as a whole: a
file over a limit, cut short, of another format or format version
(`UNSUPPORTED`), of another process, outside the encoding in any field, or
with a fail-safe entry outside the rules of 7.2 and 7.4 or of another
output, or without `authority`, `sources` or `process_settings`, or with
one of them outside its form; memory it cannot have is `RESOURCE_EXHAUSTED`, and no exception
leaves it. `read_expanded_file` is the one read path of a driver: a
regular file open on a descriptor, its size checked before it is read. A tree that 1.3
accepts never passes the depth limit (the schemas bound a point to 12
levels), nor the node limit: a node is a node of the configuration, from the
expanded tree (at most 4,000,000), or from an outputs file or enums.yaml
(at most 4,000,000 with the rest of the tree), each at most once, as the
tables of enums.yaml a process names are one section of its file (13.3). A file
over the node or size limit (64 MiB) is CF-1016 at validation.
Memory of the loader at the limits (`ctest --preset perf -R
expanded-loader`, x86-64, release flags): see D-192.

Not in phase 2: structured text is not parsed, and the block library
declares no block type until phase 6, so a tree with control programs does
not validate before phase 6.

## The codes of contract section 10

Where each error code and warning of section 10 is given, or which issue
holds it (the ruling on #100: #100 closes without the codes of stages 6 and
7, of the protocols' own refusals and of what is not in phase 2). Every code
and warning of section 10 has a row, and the protocols' `configure` codes
that other parts name are listed too. Kept current by each slice of #100.

| Code | Where |
| --- | --- |
| CF-101 | `src/tree_scan.cpp` |
| CF-102 | `src/validate.cpp` |
| CF-103 | `src/tree_scan.cpp` |
| CF-110 | `src/yaml_parser.cpp` |
| CF-111 | `src/schema.cpp`, `src/yaml_parser.cpp` |
| CF-112 | `src/yaml_parser.cpp` |
| CF-113 | `src/expand.cpp`, `src/runtime_expressions.cpp`, `src/tree_scan.cpp`, `src/yaml_parser.cpp` |
| CF-114 | `src/yaml_parser.cpp` |
| CF-201 | `src/rules.cpp`, `src/schema.cpp` |
| CF-202 | `src/expand.cpp`, `src/merged_points.cpp`, `src/rules.cpp`, `src/schema.cpp`, `src/validate.cpp` |
| CF-203 | `src/rules.cpp`, `src/schema.cpp` |
| CF-204 | `src/merged_points.cpp`, `src/rules.cpp`, `src/schema.cpp`; `retain_max_age` below 5m in `src/tag_rules.cpp` and `write_limits.max_per_day` above 100,000 in `src/point_rules.cpp` (D-127) |
| CF-205 | `src/rules.cpp`, `src/schema.cpp` |
| CF-206 | `src/schema.cpp` |
| CF-207 | `src/schema.cpp` |
| CF-208 | `src/schema.cpp`; `max_gap` with `gap_policy: illegal` in `src/modbus_rules.cpp` (D-127) |
| CF-210 | `src/schema.cpp` |
| CF-211 | `src/validate.cpp` |
| CF-212 | `src/expand.cpp`, `src/rules.cpp`, `src/schema.cpp` |
| CF-213 | `src/schema.cpp` |
| CF-214 | `src/schema.cpp` |
| CF-301 | `src/tag_names.cpp` |
| CF-302 | `src/tag_names.cpp` |
| CF-303 | `src/references.cpp` |
| CF-310 | `src/expression_types.cpp`, `src/merged_points.cpp`, `src/references.cpp`, `src/tag_names.cpp`, `src/task_rules.cpp` (the default task, D-374) |
| CF-311 | `src/tag_names.cpp` (`applies_to`); `src/expression_types.cpp` (expressions) |
| CF-312 | `src/tag_names.cpp` |
| CF-401 | `src/expand.cpp` |
| CF-402 | `src/expand.cpp` |
| CF-403 | `src/expand.cpp`; `src/tag_names.cpp` (the names of 12.5) |
| CF-410 | `src/config_eval.cpp`, `src/expand.cpp`, `src/references.cpp` |
| CF-411 | `src/expand.cpp` |
| CF-412 | `src/expand.cpp` |
| CF-413 | `src/expand.cpp` |
| CF-414 | `src/expand.cpp` |
| CF-415 | `src/expand.cpp` |
| CF-416 | `src/expand.cpp` |
| CF-417 | `src/expand.cpp` |
| CF-419 | `src/expand.cpp` |
| CF-420 | `src/expand.cpp` |
| CF-421 | `src/expand.cpp` |
| CF-422 | `src/expand.cpp` |
| CF-504 | `src/merged_points.cpp` |
| CF-505 | `src/tag_rules.cpp` |
| CF-506 | `src/tag_rules.cpp` |
| CF-507 | `src/tag_rules.cpp` |
| CF-508 | `src/tag_rules.cpp` |
| CF-509 | `src/tag_rules.cpp` |
| CW-510 | `src/tag_rules.cpp` |
| CW-511 | `src/tag_rules.cpp` |
| CF-520 | `src/expression.cpp`, `src/schema.cpp` |
| CF-521 | `src/expression_types.cpp` |
| CF-522 | `src/expression_types.cpp` |
| CF-523 | `src/config_eval.cpp`, `src/expand.cpp`, `src/expression_types.cpp`, `src/references.cpp`, `src/runtime_expressions.cpp` |
| CF-524 | `src/expression_types.cpp` |
| CF-525 | `src/runtime_expressions.cpp` |
| CF-526 | `src/expression.cpp` |
| CF-527 | `src/runtime_expressions.cpp` |
| CF-528 | `src/expression.cpp` |
| CF-529 | `src/expression.cpp` |
| CW-530 | `src/schema.cpp` |
| CW-531 | `src/runtime_expressions.cpp` |
| CF-516 | `src/merged_points.cpp` |
| CF-517 | `src/merged_points.cpp`, `src/rules.cpp` |
| CF-601 | `src/modbus_rules.cpp` |
| CF-602 | `src/modbus_rules.cpp` |
| CF-603 | `src/modbus_rules.cpp` |
| CF-604 | `src/tag_names.cpp` |
| CF-605 | `src/channel_rules.cpp` |
| CF-610 | `src/modbus_rules.cpp` |
| CF-611 | `src/point_rules.cpp` |
| CF-612 | `src/point_rules.cpp` |
| CF-613 | `src/point_rules.cpp` |
| CF-614 | `src/point_rules.cpp` |
| CF-615 | `src/modbus_rules.cpp` |
| CF-616 | `src/point_rules.cpp` |
| CF-617 | `src/point_rules.cpp` |
| CF-618 | `src/point_rules.cpp` |
| CF-619 | `src/point_rules.cpp` |
| CF-620 | `src/channel_rules.cpp` |
| CF-622 | `src/references.cpp` |
| CF-640 | `src/point_rules.cpp` |
| CW-606 | #104 (the Modbus check mode at stage 7, from the block plan; D-122) |
| CW-607 | `src/modbus_rules.cpp` |
| CW-608 | #104 (the Modbus check mode at stage 7, from the block plan; D-122) |
| CW-621 | `src/channel_rules.cpp` |
| CW-660 | #107 (the `io` `configure`, D-123) |
| CW-664 | #107 (the `io` `configure`, D-123, D-307) |
| CF-650 to CF-699 | drivers, through #104 and #102 (protocol refusals of section 13.1) |
| CF-702 | `src/output_rules.cpp` |
| CF-703 | `src/output_rules.cpp` |
| CF-704 | #104 (the Modbus `configure`, stage 7: the device's select window; D-124) |
| CF-705 | `src/output_rules.cpp` |
| CF-706 | `src/output_rules.cpp` |
| CF-707 | `src/output_rules.cpp` |
| CF-708 | `src/output_rules.cpp` |
| CF-709 | `src/output_rules.cpp` |
| CF-710 | `src/output_rules.cpp` |
| CF-711 | `src/output_rules.cpp` |
| CF-713 | `src/output_rules.cpp`; `limits.rate` on a target that is not a number too (D-127) |
| CF-714 | `src/output_rules.cpp`; a written device with `on_mismatch: warn` too (D-127) |
| CF-715 | `src/output_rules.cpp` |
| CF-716 | #104 (the Modbus `configure`, stage 7: the device's select window; D-124) |
| CF-717 | not in phase 2 (needs the programs, phase 6; D-124) |
| CF-718 | `src/output_rules.cpp` |
| CF-719 | `src/output_rules.cpp` |
| CF-720 | `src/output_rules.cpp` |
| CF-723 | `src/output_rules.cpp` |
| CF-722 | `src/output_rules.cpp` |
| CW-701 | `src/output_rules.cpp` |
| CW-721 | `src/output_rules.cpp` |
| CW-725 | `src/output_rules.cpp` |
| CF-801 | `src/tag_rules.cpp` |
| CF-802 | `src/tag_rules.cpp` |
| CF-803 | `src/tag_rules.cpp` |
| CF-811 | `src/tag_rules.cpp` |
| CF-812 | `src/tag_rules.cpp` |
| CF-813 | `src/tag_rules.cpp` |
| CF-814 | `src/tag_rules.cpp` |
| CF-815 | `src/tag_rules.cpp` |
| CW-804 | `src/tag_rules.cpp` |
| CW-805 | `src/tag_rules.cpp` |
| CF-901 | `src/task_rules.cpp` |
| CF-902 | `src/task_rules.cpp` |
| CF-904 | `src/task_rules.cpp` |
| CF-905 | `src/task_rules.cpp`; an `out` to a tag that is not internal: phase 6 (block library) |
| CF-906 | `src/task_rules.cpp` |
| CW-903 | `src/task_rules.cpp` |
| CF-910 | not in phase 2 (block library and structured text) |
| CF-911 | not in phase 2 (block library and structured text) |
| CF-912 | not in phase 2 (block library and structured text) |
| CF-913 | not in phase 2 (block library and structured text) |
| CF-914 | not in phase 2 (block library and structured text) |
| CF-915 | not in phase 2 (block library and structured text) |
| CF-916 | not in phase 2 (block library and structured text) |
| CF-917 | `src/task_rules.cpp`; `src/tag_set_builder.cpp` keeps its CF-1011 as a guard |
| CF-920 | `src/validate.cpp` |
| CF-921 | not in phase 2 (block library and structured text) |
| CF-922 | not in phase 2 (block library and structured text) |
| CF-1001 | `src/expand.cpp` (point and bit tags); `src/tag_names.cpp` (all tags) |
| CF-1002 | `src/tag_set_builder.cpp` (stage 6) |
| CF-1003 | `src/tag_set_builder.cpp` (stage 6) |
| CF-1004 | `src/tag_set_builder.cpp` (stage 6) |
| CF-1006 | `src/tag_set_builder.cpp` (stage 6) |
| CF-1007 | `src/tag_set_builder.cpp` (stage 6) |
| CF-1008 | `src/tag_set_builder.cpp` (stage 6) |
| CF-1009 | `src/tag_set_builder.cpp` (stage 6) |
| CF-1005 | `src/tag_set_builder.cpp` (stage 6) |
| CF-1010 | `src/tag_set_builder.cpp` (stage 6) |
| CF-1011 | `src/tag_set_builder.cpp` (stage 6: a refusal of `scada::tag::validate`; an internal tag, an interlock or an output's `req_auto` of a task that does not exist; an output whose `task` is not the task of the program that drives it, until #136) |
| CF-1012 | #104 and #102 (protocol refusals of section 13.1) |
| CF-1016 | #102 (the expanded files of section 13.3) |
| CF-1014 | `src/tag_set_builder.cpp` (stage 6) |
| CW-1013 | #102 (stage 7: a protocol whose driver is not installed) |
| CW-1015 | #105 (the limits of the installed units) |
| CW-1017 | `src/tag_set_builder.cpp` (stage 6; D-392, CS 0.48) |
| CF-651 | #104 (the Modbus `configure`; stage 5 gives CF-615, D-120) |
| CF-652 | #104 (the Modbus `configure`, stage 7; D-122) |
| CF-653 | #104 (the Modbus `configure`, stage 7; D-122) |
| CF-662 | #107 (the `io` `configure`, D-123) |
| CF-663 | #107 (the `io` `configure`, D-123, D-308) |
| CF-665 | #107 (the `io` `configure`, D-123) |

## The YAML subset parser

`parse_yaml` (`include/scada/conf/yaml.h`) is a **subset parser, not a YAML
parser** (D-106). It accepts exactly the subset of contract section 1.1 and
refuses everything else. The first refusal ends the parse of that file and is
its one error, with its line and column (columns count characters).

Accepted: one document of block and flow mappings and sequences; keys that
are plain or quoted scalars on one line; plain, single-quoted and
double-quoted scalars, also over several lines; literal (`|`) and folded
(`>`) block scalars with chomping and indentation indicators; comments; LF
or CRLF line ends. A file of comments only is an empty map.

Refused:

| Construct | Code |
| --- | --- |
| Anchors (`&a`), aliases (`*a`), tags (`!x`, `!!str`), merge keys (`<<`), complex keys (`? `), a collection as a key, a key over several lines | CF-110 |
| Document markers (`---`, `...`), directives (`%YAML`), several documents | CF-110 |
| A byte order mark | CF-110 |
| A mapping inside a flow sequence without braces (`[a: b]`), an empty flow entry (`[a, , b]`) | CF-110 |
| A line inside a flow collection not indented more than its key; a closing bracket there has its own message: indent the bracket, or write the collection as a block | CF-110 |
| The reserved indicators `@` and `` ` ``, an unknown escape, an escape giving U+0000 or a surrogate | CF-110 |
| Any other text outside the grammar: bad indentation, an unterminated quote, an unclosed bracket, text after a value | CF-110 |
| Two keys of one map with the same text (`a` and `'a'`) | CF-111 |
| `null`, `Null`, `NULL`, `~` as plain values, an empty value, an empty sequence item | CF-112 |
| A file over 8 MiB, more than 1,000,000 nodes in a file or 4,000,000 in the tree, more than 32 nested collections, more than 65,536 entries in a collection, a scalar over 64 KiB, a key over 64 bytes | CF-113 |
| Invalid UTF-8 (overlong forms, surrogates, above U+10FFFF, cut short), NUL, a carriage return without a line feed, other C0 control characters, DEL, C1 control characters, U+FFFE, U+FFFF | CF-114 |
| A tab anywhere but in a comment, a quoted scalar or a block scalar's content; indentation is counted in spaces | CF-114 |

The scalar limit holds for the value as it will be, whatever the input: a
scalar's lines are counted before they are stored, trailing white space of a
line is not counted (it is dropped), and the empty lines of a block scalar
are kept as a count, so that `a: |` followed by 8 MiB of empty lines costs no
memory.

Scalars are not typed here: `yes`, `010` and `0x10` are text, and their type
is decided by the schema of their key (contract 1.2, stage 3). Keys that are
equal only once typed (`16` and `0x10`) are found by stage 3 (CF-111). Template expansion (stage 4) is
#103, the tag set (stage 6) #101, the protocols' check mode (stage 7) #102.

## The node type

`include/scada/conf/node.h`. A `Document` holds the nodes of one or more
files; it is immutable, and only a `DocumentBuilder` makes one (the parser,
and later the loader of the expanded file, section 13.3). Reading a const
`Document` from several threads at once is safe: no accessor changes
anything, and there are no lazy caches.

- Nodes are `NodeId`s. `kind`, `style`, `text`, `position` (file index,
  line, column) and `location` (with the file's name). The type a schema
  gives a scalar is kept by stage 3 beside the Document, by NodeId. `entries` of a map and `items` of a sequence are
  spans, in the order of the file; on another kind of node they are empty.
  No accessor throws; an id of another document ends the process, as a
  programmer error that input cannot cause. A moved-from Document must not
  be read.
- `find(map, key)` is a binary search over the map's keys sorted once at
  build time: O(log n) in the map's entries.
- Memory: 20 bytes per node, 12 bytes per map entry, 4 bytes per sequence
  item, and the bytes of the scalars' text. A map entry is two nodes, so the
  structure costs at most 26 bytes per node: 26 MB at the node limit of a
  file (1,000,000 nodes), 104 MB at the tree's (4,000,000). The text is at
  most the file's bytes, and up to 1.5 times them where escapes such as `\P`
  give longer characters. Stage 3 and stage 5 keep every file's `Document`,
  and its table of types (1 byte per node), until validation ends; each
  file's bytes are freed as soon as it has parsed, so the tree is not held
  twice.
- Measured peak (x86-64, the whole of `validate_tree`): 541 MB for a tree at
  every limit at once: 256 MiB in 37 files, 3,974,081 nodes, and 248 MiB of
  double-quoted scalars of `\P` escapes, whose text is 1.5 times their
  input. The same tree with a file of 496,000 schema errors in place of
  one 4 MB file: 529 MB. Errors cost no memory beyond the first 2,000 of a
  stage, as stage 3 gives each error to the report at once (a `oneOf`
  branch holds at most 1,000 and a count). Real trees are a few MB.
  `scada-conf` runs validation of an untrusted tree under a memory limit of
  its own sized from this figure (#102).

## Interfaces

- `include/scada/conf/diagnostic.h`: `Diagnostic`, `Diagnostics`, `Report`.
- `include/scada/conf/tree.h`: `classify_path`, `scan_tree`, `Tree`.
- `include/scada/conf/node.h`: `Document`, `DocumentBuilder`, `Entry`,
  `SourcePosition`, the tree of parsed files.
- `include/scada/conf/yaml.h`: `parse_yaml`, the subset parser.
- `include/scada/conf/scalar.h`: the text forms of integers, decimals,
  booleans, durations, sizes and percentages (contract 1.2, 2.2).
- `include/scada/conf/names.h`: the name grammars of section 2.1 and the
  address and time forms the schemas check.
- `include/scada/conf/expression.h`: the lexer and parser of the expression
  grammar (contract 5.6), giving a tree or one located error.
- `include/scada/conf/schema.h`: `SchemaSet`, the compiled schema files and
  the validator of stage 3.
- `include/scada/conf/expand.h`: `expand_tree` and `ExpandedTree`, stage 4.
- `include/scada/conf/expanded_config.h`: `ExpandedConfig`, its writer and
  its loader, the expanded file of contract 13.3, for `scada-conf` and the
  drivers.
- `include/scada/conf/config_id.h`: `config_id` of a tree (12.8),
  `ConfigIdStream` (from libscada-common since D-210), `digest_tree` (stage 1 of a directory with its
  `config_id`, without holding the tree; with a `TreeSink` it also hands
  the second pass's bytes on, which a commit writes as the version's tree,
  D-210) and `hex_text`.
- `include/scada/conf/validation_child.h`: the validation child of 13.1
  (D-205). `validation_child_main` is the child, which `scada-conf
  --validate-child` runs. `validate_in_child` is root's side: it runs the
  child on `staging/` as `scada-check` with the held host lock, writes the
  version's files from its stream, and re-checks what it sent, among it
  that every expanded file gives the tree's one `generation_change_limit`,
  which a commit's observer uses (D-210). Anything wrong is CF-1012
  `validation could not run: {reason}`.
- `include/scada/conf/validation_stream.h`: the child's stream (the report,
  ids, `tag-set.json`, `tag-set-names.json`, the expanded files, each
  bounded) and `StreamReceiver`, root's reader of it.
- `include/scada/conf/tag_set_names.h`: `tag-set-names.json` (12.3), its
  writer and strict reader (D-205).
- `include/scada/conf/references.h`: `check_references`, the part of stage 5
  that needs no point tags.
- `include/scada/conf/types.h`: `ScalarType` and `ScalarTypes`, the types
  stage 3 gives the scalars of a Document.
- `include/scada/conf/read.h`: typed reads of a scalar node (`to_int64`,
  `to_uint64`, `to_decimal`, `to_bool`, `to_duration_ns`, `to_raw_pattern`,
  `is_integer_form`), each a `Result`, for later stages and the drivers.
- `include/scada/conf/defaults.h`: the defaults of the keys that the
  validator and the drivers both apply (4.1, 4.6, 4.7, 4.10, 7.2, A.1), one
  table of constants, header only (D-185); `Defaults.*` pins each to the
  contract's number.

## The schema files

`schemas/*.schema.json` are JSON Schema 2020-12, one per file type, from the
tables of the contract, which win where the two disagree (D-69). They are
read with the YAML subset parser and built into the library at configure
time (`CMakeLists.txt`). The keywords the validator reads, each with its
code, and the project keywords `x-scada-*` are listed in contract Annex C;
to another JSON Schema validator the `x-scada-*` keywords are annotations,
so it checks structure only. A schema file this validator cannot compile is
a defect of the software, found by `BuiltinSchemas.AllCompile`.
- `include/scada/conf/tag_set.h`: `UidLookup`, `SystemUidLookup`,
  `FixedUidLookup`, `Users` and `BuiltTagSet`, the inputs and the result of
  stage 6.
- `include/scada/conf/validate.h`: `validate_tree` and
  `validate_and_expand`, the entry points that run the stages. Memory that
  runs out in any stage is `RESOURCE_EXHAUSTED`, never an exception (D-201;
  `scada-conf-validate-memory-test`, built without a sanitizer only).
- Namespace `scada::conf`; CMake target `scada::conf`.

```cpp
#include "scada/conf/validate.h"

const scada::conf::SystemUidLookup lookup;
const scada::Result<scada::conf::Report> report = scada::conf::validate_tree(
    "/var/lib/scada/conf/staging", scada::conf::Users::on_unit(lookup));
if (report.ok()) {
    for (const scada::conf::Diagnostic& d : report.value().errors) {
        std::cout << scada::conf::format(d) << '\n';
    }
}
```

`validate_tree` fails only when the tree cannot be read at all or the
user database cannot be read; a wrong tree gives a report with errors.

## How to test it

```
ctest --preset dev -R 'scada-conf|_fuzz-corpus'
```

- `tests/`: unit tests. `tree_scan_test.cpp` builds trees in a temporary
  directory, for what git cannot hold (links, FIFOs, sockets, large files,
  20,000 entries).
- `reference/` (test only, not installed): the expression parser as it
  was before #253 (D-296). `tests/expression_differential_test.cpp` and
  `fuzz/expression_differential_fuzz.cpp` check that the library's parser
  gives the same tree, or the same error to the byte, for every input.
  Delete all three in the pull request that next changes the grammar of
  5.6.
- `tests/corpus/`: the conformance corpus of contract section 14, run by
  `corpus_test.cpp` in an executable of its own (`scada-conf-corpus-test`),
  with its own time limit; its README gives the format.
- `tests/yaml_test.cpp`: every construct of the subset, accepted and refused,
  with its code, line and column, and each parsing limit.
  `tests/yaml_limits_test.cpp` holds the default limits at N and N + 1 (a
  file of 8 MiB, a million nodes, 65,536 entries), an executable of its
  own with its own time limit (`scada-conf-yaml-limits-test`, #164); the
  helpers both use are in `tests/yaml_cases.h`.
- `fuzz/`: fuzz targets with their seed corpora (`ctest --preset fuzz` in the
  `fuzz` build): `path_class_fuzz` (stage 1 paths), `yaml_fuzz` (the
  parser; its seeds hold the contract's examples and every refused
  construct), `schema_fuzz` (stage 3 over any file that parses) and
  `expression_fuzz` (the expression grammar against a second writing of
  it with its own lexer: both must accept the same texts, refuse with the
  same code and column, and build the same tree; its seeds are the cases
  of conformance test 11 and the limits),
  `expression_differential_fuzz` (the parser against its copy from
  before #253; seeded as `expression_fuzz`),
  `scalar_fuzz` (the scalar forms against a second writing of their
  grammars), `tree_fuzz` (`validate_tree` over small trees seeded with
  the corpus) and `validation_stream_fuzz` (root's receiver of the
  validation child's stream, and the reader of `tag-set-names.json`).
  `yaml_fuzz` checks that a parse gives a document or exactly one error
  inside the input, that no limit is exceeded, that every node lies inside
  the input, and that a document written back in the subset parses to the
  same tree.
- `tests/schema_test.cpp`: each keyword of the validator with its code, and
  the built-in schemas against the contract's examples.
  `tests/schema_limits_test.cpp` checks that typed keys cost linearithmic
  time, over files of 4,096 and 65,536 keys, in an executable of its own
  (`scada-conf-schema-limits-test`, #164); `tests/schema_cases.h` holds
  the schema set both build.
- `tests/expand_test.cpp`: each step of the merge order and each CF-4xx
  code, with the instance and the template line of its errors.
- `tests/limits_test.cpp`, `tests/tree_limits_test.cpp` and
  `tests/expression_limits_test.cpp`: the point limit of an instance
  (CF-414), the limits of the expanded tree (nodes, tags, the work budget
  and its weighting of expressions) at their edges, and the parse of each
  expression once for all its evaluations. Each makes millions of nodes or
  units of work, so each is an executable of its own
  (`scada-conf-limits-test`, `scada-conf-checked-values-limits-test` for
  the bound of the checked values of D-115, `scada-conf-tree-limits-test`,
  `scada-conf-expression-limits-test`) with its own time limit; the cases
  they share are in `tests/expand_cases.h`. The point limit at N + 1 is
  `tests/limits_past_test.cpp` (`scada-conf-limits-past-test`), apart
  from the one at N, so that each has its own time limit (#190); both
  build their tree with `tests/point_limit_tree.h`. Under ThreadSanitizer
  the whole chain at 65,536 points runs in three parts instead
  (`scada-conf-limits-merged-test`, `-rules-test` and `-stages67-test`,
  `tests/point_limit_parts.h`; #342, D-267). Each runs stages 1 to 4 and
  one of: stage 5's merged-point checks, stage 5's other rules, or stages
  6 and 7. The rest is left out through the test-only `TestSkips` of
  `src/validate_internal.h`, a header that is not installed, and each
  part checks through `TestStageWork` that its own stage walked all
  65,536 points. The three parts run in every build; `scada-conf-limits-test` runs in every build
  but that one.
- `tests/validation_child_test.cpp`: the validation child's code
  in-process, the way the sanitizer builds test it, and each of root's
  checks, by changing what the child sends.
  `tests/validation_child_process_test.cpp`
  (`scada-conf-validation-child-test`, no sanitizer) runs the real
  `scada-conf --validate-child`; as root it runs as nobody.
  `tests/validation_child_sanitizer_test.cpp`
  (`scada-conf-validation-child-sanitizer-test`, sanitizer builds only)
  starts the same executable itself, without 13.1's limits, which the
  sanitizer runtimes cannot run under. It checks the stream, the exit
  status and that no sanitizer reported anything (D-343).
  `scada-conf-test-checker-no-sanitizer-test` fails if the test checker of
  a sanitizer build links a sanitizer runtime: its exit 1 must stay a
  refusal, never a sanitizer's abort (D-343).
  `tests/validation_child_memory_perf_test.cpp` (perf) is the gate of the
  child's limits on the largest tree of 1.3. To measure by hand, set
  `SCADA_VALIDATION_DEVICES` and `SCADA_VALIDATION_DATA_MIB`.
- `tests/config_eval_test.cpp`: the values of configuration expressions and
  the failures that are CF-410.
- `tests/references_test.cpp`: each check of stage 5 on a whole tree.
- `tests/short_names_test.cpp`: C() and T() of short and long names, the
  digits computed apart from the code.
- `tests/tag_set_builder_test.cpp`, with `tests/short_names_test.cpp` in
  `scada-conf-tag-set-test`, an executable of its own with its own time
  limit: stage 6 against the tables of 12.2 to
  12.4, each code of 10.10 with its line, offline mode, the uid lookup's
  errors, and conformance tests 13 (what changes `config_hash`, ring sizes)
  and 14 (short names that depend on their own name only, CF-1006 by a test
  hook); the trees and the text form of a tag set are in
  `tests/tag_set_cases.h`. The corpus test checks that every tag set the
  corpus builds passes `scada::tag::validate`, and pins the tag set and
  `config_hash` of `s5-valid-contract-examples` (conformance test 1). Its
  `s6-` cases are conformance tests 2, 13 and 14 for stage 6 (D-165): a tree
  per code a committed tree can give, hashes equal or not between cases
  (`same-hash-as`, `other-hash-than`), the rings of 1,024 and 4,096 entries,
  and maps of generated names that change only in one channel or task
  (`names`, `same-names-as`).
- `tests/tag_names_test.cpp`: the tags of the expanded tree (point, bit and
  generated tags and their types, CF-301, CF-302, CF-403, CF-1001), the
  references to them outside expressions (CF-310, CF-311, CF-312, CF-604),
  and one cause at many instances given once. `tests/tag_names_prefix_test.cpp`:
  the tags under a prefix, in the order of names, for the patterns of
  run-time expressions.
- `tests/runtime_expressions_test.cpp`: the run-time expressions against
  the tags (D-117): types, cycles of virtual tags and interlocks, task
  windows, BOOL results, grouping, and what is kept.
  `tests/runtime_limits_test.cpp` (`scada-conf-runtime-limits-test`, an
  executable of its own) bounds the work of patterns over tens of
  thousands of tags: each pattern a vertex walked once, resolved once for
  all its uses.
- `tests/tag_rules_test.cpp`: the retain keys, logging and alarms of the
  tags (D-119), at instances and past the tag limit.
- `tests/expression_types_test.cpp`: each row of the operator and function
  tables of contract 5.6 for configuration expressions.
