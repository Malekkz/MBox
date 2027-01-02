# Contract: configuration schemas

| | |
| --- | --- |
| Contract version | 0.69 |
| Tree format | 1 (section 11) |
| Status | Accepted for phase 2 implementation; becomes 1.0 when phase 2 passes its acceptance tests (issue #98, P2-01). Its rulings were made by the product owner on 2026-11-23 (section 15). |
| Implements | Reference architecture 1.2, sections 12, 7.3, 7.4, 7.6, 8, 9.1, 10.1, and the configuration lines of 4.3, 6, 14.4 and 17.7 |
| Agrees with | Tag database contract 2.11 (sections 2, 3, 5, 8, 12, 13.2, 14 and 14.1); driver interface contract 0.36 (`driver-interface.md`, #99), except at the open points of #136 |
| Owners of this contract | `scada-conf`, `libscada-conf` |

This contract fixes the configuration tree that people write by hand. It has
four parts:

- what each file may contain: the keys, their types, defaults and limits,
  written as tables (sections 3 to 9, annexes A and B);
- the rules a schema cannot express: template expansion, the merge order,
  name rules, the expression grammar, cross-file validation with error codes
  (sections 4, 5 and 10);
- how the tag-set definition of the tag database and its `config_hash` are
  computed from a valid tree (section 12);
- how a committed tree reaches the services (section 13).

**This contract owns every configuration key.** Every key name, type,
default and validation code of the configuration tree is defined here. The
driver interface contract defines what the driver framework and the
protocols do with them, cites them by name, and gives no default of its own.
Section 4.10 lists the keys both contracts use.

The tables are normative. P2-03 (#100) turns them into JSON Schema files, one
per file type, under `libs/scada-conf/schemas/`. When a table and a schema
file disagree, the table wins and the file is fixed (D-69). Annex C lists
every key that takes several shapes.

The words **must**, **should** and **may** are used as in the reference
document. "Phase 2" means what P2-03 to P2-07 build. A key or value marked
**reserved** is part of the format but refused by the validator of this
version (error CF-210), so a later version can accept it without a format
change (section 11). A place marked **(ruling X-n)** or **(O-n)** follows a
ruling of the product owner of 2026-11-23. X-n refers to the list of
conflicts in the device survey of 2026-11-22 (not in the repository); O-n
to section 15. Section 15 lists every ruling with its reason and the options
not taken.

Device facts quoted in this document come from the device survey of
2026-11-22 (not in the repository) and are described generically. Every
address, register number and name in the examples is invented.

## Contents

1. File tree, YAML subset and errors
2. Common definitions
3. `system.yaml`
4. Templates and device instances
5. Tags and expressions
6. Logging
7. Areas, outputs, interlocks and safe states
8. Alarms
9. Control
10. Validation rules and error codes
11. Versioning and migration
12. Tag set and `config_hash`
13. Apply: how a committed tree reaches the services
14. Conformance tests
15. Rulings of the product owner
16. Differences from the reference document
17. Change log

Annex A: the Modbus protocol schema. Annex B: the `io` protocol schema.
Annex C: keys with several shapes.

## 1. File tree, YAML subset and errors

The tree is the set of files of one configuration version. Where the
versions are kept, and how one becomes active, is section 13. `scada-conf`
validates a whole tree, never a single file alone.

| Path | Schema | Content | Section |
| --- | --- | --- | --- |
| `system.yaml` | `system` | Unit identity, node role, time, network, storage, upstream, email, limits, data plane, real-time settings. Required | 3 |
| `areas.yaml` | `areas` | Areas and their control authority | 7.1 |
| `templates/<name>.yaml` | `template` | One device template per file. No subdirectories | 4 |
| `drivers/<protocol>/<channel>.yaml` | `channel` plus the protocol's schema | One channel and its devices per file | 4.6 |
| `tags/*.yaml` | `tags` | Internal, manual and virtual tags | 5 |
| `enums.yaml` | `enums` | Value tables shared by templates and tags | 5.5 |
| `outputs/*.yaml` | `outputs` | Outputs and interlocks | 7 |
| `alarms/*.yaml` | `alarms` | Alarms not given with a point or tag, priorities and classes | 8 |
| `logging.yaml` | `logging` | Aggregate tiers and logging policies | 6 |
| `control/tasks.yaml` | `tasks` | Tasks and the order of their programs | 9.1 |
| `control/*.yaml` (other than `tasks.yaml`) | `program` | Function block programs | 9.2 |
| `control/*.st` | ST grammar | Structured-text programs | 9.3 |
| `security.yaml` | reserved | Roles, password and session policy, TLS (phase 4) | |
| `notifications.yaml` | reserved | Email rules and recipients (phase 7) | |
| `screens/*.json`, `symbols/*.json` | reserved | Screens and symbols (phase 8) | |
| `link.yaml`, `drivers/link/*.yaml` | reserved | Node link (phase 11) | |

- `<protocol>` is the name of a protocol schema: `modbus` (Annex A) and `io`
  (Annex B) in phase 2. A protocol name is at most 10 bytes of
  `[a-z0-9]`. A directory under `drivers/` with another name is CF-101.
- `<channel>` is the channel's name, and the file name must equal the
  `channel.name` key (CF-102). `<name>` of a template file must equal its
  `template` key (CF-102). A file name is the name plus `.yaml`, and
  templates have no subdirectories, so a reference finds its file without a
  search.
- A reserved file, or any file not listed above, is CF-101. Names that start
  with `.` are not exempt: an editor's backup file in the tree is an error,
  so that what is validated is exactly what is committed.
- The tree holds regular files and directories only. A symbolic link, a
  FIFO, a socket or a device node is CF-101; files are opened without
  following links and never outside the tree's root. A path is ASCII, its
  components follow the grammar of the table (`[a-z0-9_]` plus the
  extension), and `/` is the separator; anything else is CF-101. An
  imported archive (reference 12.7) whose member has `..` or an absolute
  path is refused before anything is extracted.
- User accounts, password hashes and secret values are never in the tree
  (reference 12.1, 13.3). A secret is referenced by name (section 2.6).
- The files that `scada-conf` writes beside a tree (expanded files, the tag
  set, the name map, metadata) are not part of it and are not validated as
  configuration (section 13.2).

### 1.1 The YAML subset

Decision D-70. A file must be in this subset of YAML 1.2. Anything outside it
is CF-110, with the line and column of the first offending token. How a
scalar gets its type is section 1.2, not a YAML schema.

| Allowed | Not allowed |
| --- | --- |
| UTF-8 without a byte order mark; LF or CRLF line ends | Other encodings; a NUL byte; other control characters outside strings, except tab in comments |
| One document, without `---` or `...` markers | Several documents; directives (`%YAML`, `%TAG`) |
| Block and flow mappings and sequences | Anchors (`&a`), aliases (`*a`), merge keys (`<<`) |
| Keys that are plain or quoted scalars | Complex keys (`? `), keys that are collections, duplicate keys after typing (CF-111) |
| Plain, single-quoted and double-quoted scalars; literal (`\|`) and folded (`>`) block scalars | Tags (`!x`, `!!str`) |
| Comments (`#`) | `null`, `Null`, `NULL`, `~` or an empty value; a key must have a value (CF-112) |

Reason: anchors, merge keys and tags let one line change values far away and
make "file and line" of an error ambiguous; templates (section 4) are the
mechanism for reuse.

The subset in detail (D-106):

- A file gives at most one stage 2 error: the first refusal ends its parse.
  Columns count characters (code points), not bytes; the offset of CF-114
  counts bytes from 0.
- Invalid UTF-8, a NUL, a CR without LF, the C0 and C1 control characters,
  DEL and the non-characters U+FFFE and U+FFFF are CF-114 anywhere. A tab is
  CF-114 outside a comment, a quoted scalar and the content of a block
  scalar: in indentation, between tokens, in a plain scalar and on a blank
  line, YAML white space is spaces only.
- `null`, `Null`, `NULL` and `~` as plain values, an empty value and an
  empty sequence item are CF-112. As keys, and quoted, they are text.
- An escape that gives U+0000 (`\0`, `\x00`, `\u0000`) is CF-110. An escape
  of a surrogate code point (`\uD800` to `\uDFFF`) is CF-110, also when two
  of them form a pair: a character above U+FFFF is written as itself or as
  `\U` with eight digits. The other escapes of YAML 1.2 are accepted; the
  schema decides whether a control character may stand in a value
  (section 2.1).
- A flow mapping is written in braces. A single-pair mapping inside a flow
  sequence (`[a: b]`) is CF-110.
- Every line inside a flow collection, its closing bracket included, is
  indented more than the key or the sequence item that holds the
  collection. A closing bracket at the key's indentation is CF-110 with its
  own message, which says to indent the bracket or to write the list as a
  block:

  ```
  ports: [
    502,
  ]
  ```

  is CF-110 at 3:1.

### 1.2 Scalar typing

Every scalar is read as text first, with its quoting style. Its type is then
decided by the schema of the key it is the value of (or, for a map key, by
the key type the schema gives that map). No YAML schema is involved, so the
same text means the same thing whatever parser is used.

| Schema type | Plain scalar accepted | Quoted scalar | Example |
| --- | --- | --- | --- |
| string, name, identifier, text | The text as written | The text | `label: 0123` is the string `0123` |
| integer | `-?(0\|[1-9][0-9]*)` or `0x[0-9a-fA-F]+`, no sign on hex | Refused (CF-203) | `register: 0x10` is 16 |
| decimal | `-?(0\|[1-9][0-9]*)(\.[0-9]+)?([eE][-+]?[0-9]+)?` | Refused | `gain: 0.1`, `limit: 1e3` |
| number (integer or decimal) | Either form; the written form is kept (below) | Refused | `gain: 10` is an integer, `gain: 10.0` a decimal |
| boolean | `true`, `false` exactly | Refused | `True`, `yes`, `on` are CF-203 |
| duration, size, percentage | Section 2.2 | The same text | `5s` |
| expression | Any text | Any text | `"ct_primary / 1000"` |
| number or expression | A number by the rules above, otherwise an expression | An expression | `gain: 2` is a number, `gain: "k * 2"` an expression |

- An integer must fit its key's range (section 2.3); a decimal must be finite
  in binary64, and a decimal that is not zero must not round to zero
  (`1e-400` is CF-203, not 0). `+5`, `1.`, `.5`, `010`, `1_000`, `0o17` and `0b1` match no
  rule and are CF-203 where a number is expected; where a string is
  expected they are strings.
- **The written form is kept.** A decimal literal whose value is a whole
  number (`10.0`) stays a decimal. Where a rule depends on whether a number
  is an integer (the derived value type of section 4.7), the written form
  decides.
- Map keys are typed the same way. A map whose schema has integer keys
  (`bits`, enumerations, `map` of a quality rule, `states`, `values`) reads
  `0`, `3` and `0x10` as integers; `"01"` quoted is refused there. A map
  whose schema has boolean keys (`values` of a BOOL point) takes `true` and
  `false`. Two keys that type to the same value (`16` and `0x10`) are
  CF-111.

### 1.3 Limits

Each limit is checked before the work it bounds, so that a hostile or broken
tree (an imported archive, reference 12.7) cannot exhaust the validator.
Exceeding one is CF-113, naming the limit.

| Item | Limit |
| --- | --- |
| A file | 8 MiB |
| A tree | 20,000 files and 256 MiB |
| Nodes (scalars and collections) of a file | 1,000,000 |
| Nodes of a tree | 4,000,000 |
| Nesting depth of a file | 32 |
| Entries of one map or sequence | 65,536 |
| A scalar | 64 KiB |
| A key | 64 bytes |
| A `.st` file | 1 MiB, nesting depth 32, 100,000 statements |
| An expression (configuration or run time) | 4,096 bytes, depth 32 |
| A range of `repeat` | 65,536 values, checked before it is iterated |
| Points of one template after expansion | 65,536 (CF-414) |
| Health rules that apply to one point (section 4.9) | 16 (CF-617) |
| Tags of the expanded tree | `limits.max_tags`; expansion stops when it is passed (CF-1001) |
| Errors and warnings reported | The first 1,000 of each, then a count |

### 1.4 Errors, their location and their order

Every error and warning names a file, a line and a column (1-based), a code
and a fixed message (section 10). A value that came from a template names the
instance first and then the template file and line it came from (#103):

```
drivers/modbus/line1.yaml:14:7: error CF-402: tag name ps1.pump_station_number_one.fm1.flow_total_since_commissioning is 131 bytes, the limit is 127
  from template templates/flow_meter_x.yaml:22:9 (point flow_total_since_commissioning)
```

Validation runs in stages. A stage runs only when the stages before it found
no error, except stage 3, which checks every file that parsed in stage 2.

| Stage | What | Codes |
| --- | --- | --- |
| 1 | The tree: paths, file kinds, sizes | CF-101, CF-103; CF-113 for the file and tree size limits |
| 2 | Parsing of every file | CF-110 to CF-114; CF-113 for the node, depth, entry, scalar and key limits; CF-920 at 1:1 on every `control/*.st` file (section 9.3) |
| 3 | Schema of each file (before expansion; expression strings are checked as text) | CF-2xx (CF-212 on a name written in the file); CF-102 at the line of the name key; CF-111 for keys that are equal only once typed (section 1.2); CF-517 when its keys are in one point object; CF-520, CF-526, CF-528 and CF-529 for the syntax of an expression (D-109) |
| 4 | Expansion of templates and instances | CF-4xx; CF-113 for the `repeat` limit; CF-1001 when the expanded tags pass `limits.max_tags` (expansion stops); CF-212 on a name made by expansion |
| 5 | Names, references and cross-file rules of the expanded tree | CF-3xx, CF-5xx to CF-9xx (CF-517 when merging brought its keys together) |
| 6 | The tag set, which gives the `config_hash` the expanded files carry | CF-10xx, but CF-1001, CF-1012 and CW-1013 |
| 7 | Each protocol's check mode on the expanded files, run by `scada-conf` (section 13.1) | CF-641 to CF-649 and CW-641 to CW-649 (the shared driver framework), CW-606, CW-608 and CW-609 (the framework, from the block plans), CF-650 to CF-699, CW-1015 (`io`, 0.65), CF-1012, CW-1013 |

A code belongs to the stage in which it arises; the table lists where each
can arise, and the corpus (test 5) pins it. Within a stage, errors are
sorted by file path (bytes), line, column and code; the cap of 1,000
reported errors (section 1.3) applies in that sorted order, so the same tree
always reports the same first 1,000. Warnings follow the same order and are reported only when no stage
gave an error. A tree with an error is not committed (reference 12.4). A
tree with warnings only can be committed; the warnings are shown and kept
with the commit.

## 2. Common definitions

### 2.1 Names

| Name | Grammar | Length | Examples |
| --- | --- | --- | --- |
| Tag name | Segments joined by `.`; a segment is `[a-z0-9][a-z0-9_-]*` | 1 to 127 bytes (tag database contract 14), after expansion (section 4.5) | `ps1.pump2.flow`, `sys.drv.line1.state` |
| Point name (in a template) | One or more segments, as a tag name | 1 to 127 bytes; the full tag name is checked | `flow`, `meter.power`, `pv3.voltage` |
| Device name | As a tag name. It is the prefix of the device's tags | 1 to 100 bytes (below) | `ps1.fm1` |
| Identifier | `[a-z][a-z0-9_]*` | 1 to 31 bytes | template, policy, area, channel, task, program, block, alarm, parameter, enumeration and interlock names |
| Poll group name, tier name | `[a-z0-9][a-z0-9_]*`, not all digits | 1 to 8 bytes | `fast`, `1m`, `15m` |
| Protocol name | `[a-z0-9]+` | 1 to 10 bytes | `modbus`, `io` |
| Unit id | `[a-z0-9][a-z0-9-]*` | 1 to 31 bytes | `site-0042` |

- Tag names are unique across the unit (reference 12.2). A user tag name must
  not start with the segment `sys`, which is kept for generated system tags
  (CF-301). A user tag name must not end in a segment that a generated tag
  appends to it (section 12.5) when that would make two tags of one name
  (CF-302).
- Channel names are unique across the unit. Owner and queue names of the tag
  database are at most 31 bytes; they are generated from channel and task
  names by the short-name rule of section 12.3, so the names users write are
  not shortened for them (D-75).
- **Device names are at most 100 bytes**, so that the longest generated
  system tag of a device, `sys.dev.<device>.<name>` with the 18-byte names of
  the driver interface contract, fits 127 bytes. Every generated name is
  still checked (CF-403).
- Free text (`description`, `message`, `guidance`, `label`, `unit`) is UTF-8
  without control characters, at most 1,024 bytes, `unit` at most 32 bytes.
  A `label` holds a device-side identifier as the device documents it (for
  example a reference of up to 129 characters, case sensitive), never
  forced into the tag-name grammar.

### 2.2 Durations, sizes and percentages

- A **duration** is a string: a whole number without sign followed by a unit,
  `ms`, `s`, `m`, `h`, `d`, or `y` (365 days, for retention only). Examples:
  `100ms`, `5s`, `90d`, `10y`. No fractions and no compound forms: write
  `1500ms`, not `1.5s` or `1s500ms`. Each key gives its range; `0s` only where
  the key allows it.
- A key whose name ends in `_ms` or `_s` takes a whole number of that unit, as
  in the reference examples (`alarm_offset_ms: 500`). This form is used where
  the value goes unchanged into the tag set (`heartbeat_check_ms`).
- A **size** is a string: a whole number followed by `B`, `KiB`, `MiB`,
  `GiB` or `TiB`.
- A **percentage** is a string of a decimal number followed by `%`: `0.5%`.
  Where a key takes "a number or a percentage" (`deadband`), a percentage
  is relative to the tag's `range` (section 5.1), which must then be given
  (CF-505). A deadband is at least 0, as a number or a percentage; a
  negative one is CF-204.

### 2.3 Numbers and values

- Integers are 64-bit. A key typed `uint64` accepts 0 to 2^64 − 1; every
  other integer key accepts −2^63 to 2^63 − 1, narrowed by its stated range.
  A **raw pattern** (`invalid_values`, `raw` values of section 7.2) accepts
  0 to 2^64 − 1 in decimal or hexadecimal, and a negative decimal, read as
  the two's complement of the raw type's width.
- Decimal numbers are read as the nearest binary64 value. Where exactness
  matters (scaling), a key offers an integer form (`divide_by`, section 4.7).
- A value for a tag (a safe value, a substitute, a limit) must fit the tag's
  type: a BOOL takes `true` or `false`, an INT64 or UINT64 an integer in
  range, a FLOAT64 any finite number.

### 2.4 Configuration expressions

Some keys of templates take an **expression** over constants, template
parameters and `repeat` variables, evaluated during expansion (section 4.5,
step 7): `when`, addresses, `scale`, `repeat` ranges, `identify` values. A
key typed "number or expression" accepts a number or a string, and a string
is an expression (section 1.2). The grammar is that of section 5.6, with the
additions for configuration expressions given there (strings, `in`,
ranges). An expression that refers to an unknown name, has the wrong type,
divides by zero or overflows is CF-410.

```yaml
when: "has_meter"
scale: { gain: "ct_primary / 1000" }                 # REAL: 250 / 1000 is 0.25
address: { table: holding, register: "100 + 2 * (n - 1)", type: int16 }
```

### 2.5 Patterns

A **name pattern** matches tag or point names: `*` matches any characters
within one segment, `?` exactly one character of a segment.
`ps1.inv*.power` matches `ps1.inv1.power` and `ps1.inv12.power`, not
`ps1.inv1.dc.power`. Name patterns are resolved during validation, never at
run time. A name pattern that matches nothing is CF-311.

A **text pattern** (identity checks, section 4.8) matches free text: `*`
matches any characters, `?` one character, `\` makes the next character
literal; the whole text must match. It has no other operators, so matching
takes time linear in the text and the pattern. It is not a regular
expression.

### 2.6 References

| Reference | Form | Resolved against |
| --- | --- | --- |
| Tag | A tag name | Every tag of the expanded tree, generated tags included (section 12.5) |
| Point (inside a template) | A point name | The points of the same template after expansion |
| Template, policy, area, enumeration, interlock, program, task | An identifier | The definitions of that kind |
| Poll group | A poll group name | The poll groups of the device's channel |
| Secret | `{ secret: <identifier> }` | The secrets store (reference 13.3) |

A reference that does not resolve is CF-310. A **secret** reference is the
only form a secret may take: a key that a schema marks "secret" refuses a
plain string (CF-213). Phase 2 has no secrets store, so a secret reference
anywhere is CF-214 ("secrets are not available in this version").

The store's key is held by root (reference 13.3), so an unprivileged service
asks a privileged one for a secret. The rule that makes such a request
decidable from the tree: **a process may read exactly the secrets that the
files it loads reference**, as listed in its expanded file (section 13.3).
The secret's value never enters the tree, an expanded file, a tag or a log.
## 3. `system.yaml`

```yaml
unit:
  id: site-0042
  name: Pump Station 1
time:
  timezone: Etc/UTC
  sync:
    mode: ntp
    servers: [10.0.0.1, 10.0.0.2]
    alarm_offset_ms: 500
    alarm_unsynced_s: 600
storage:
  free_space_alarm: 10%
data_plane:
  heartbeat_check_ms: 250
```

| Key | Type | Required, default | Meaning |
| --- | --- | --- | --- |
| `format` | integer | 1 | Tree format, 1 for this contract (section 11). It may be left out while the tree is of format 1, as the example of reference 12.3 is; a tree of a later format must state it |
| `unit.id` | unit id | required | Identity of the unit: audit, upstream, node link |
| `unit.name` | text, at most 64 bytes | required | Display name |
| `node.role` | `standalone`, `master`, `slave` | `standalone` | Reference 17.1. `master` and `slave` are reserved until phase 11 |
| `time.timezone` | IANA zone name | required | For display and schedules only; every stored time is UTC (reference 12.2) |
| `time.sync.mode` | `ntp`, `ptp`, `none` | `ntp` | Reference 12.3 |
| `time.sync.servers` | list of host names or IPv4 or IPv6 addresses, 1 to 8 | required unless `mode: none` | The unit's time client resolves the names itself; no driver worker is involved, so the literal-address rule of TCP channels (O-7) does not apply |
| `time.sync.alarm_offset_ms` | 1 to 60,000 | 500 | System alarm above this offset |
| `time.sync.alarm_unsynced_s` | 10 to 86,400 | 600 | System alarm when not synchronised for this long |
| `network.hostname` | host name | the unit id | Applied by `scada-sys` (reference 12.6) |
| `network.interfaces[]` | list | none | `name` (interface name), `zone` (`field` or `management`, reference 13.6), `addresses` (list of CIDR), `gateway`, `dns` (list) |
| `storage.free_space_alarm` | percentage | `10%` | Reference 9.4 |
| `conf.keep_versions` | 5 to 1,000 | 50 | Committed versions kept in the version store (section 13.2) |
| `storage.journal_reserve` | size | `2GiB` | Space kept for journals and configuration (reference 14.4) |
| `upstream` | map | absent: no upstream | `url` (HTTPS), `auth` (`certificate` or `token`, each a secret), `order` (`newest_first` or `oldest_first`, default `newest_first`), `rate_limit` (size per second), `window` (`from`, `to` as `HH:MM` in the unit's zone). Used from phase 10 |
| `email` | map | absent: no email | `server`, `port` (default 587), `tls` (`starttls` or `implicit`, default `starttls`), `username`, `password` (secret), `from`. Used from phase 7 |
| `limits.max_tags` | 1 to 1,000,000 | 50,000 | Tags of the tag set, generated tags included (CF-1001). The tag database limit is 1,000,000 |
| `limits.max_devices` | 1 to 10,000 | 1,000 | Devices of the unit (CF-1002) |
| `limits.max_devices_per_channel` | 1 to 256 | 247 | Devices of one channel (CF-605) |
| `limits.max_channels` | 1 to 1,000 | 300 | Channels of the unit (CF-1002). Each channel is an owner of the tag database, which allows 1,023 owners in all (tag database contract 14) |
| `data_plane.heartbeat_check_ms` | 1 to 60,000 | 250 | How often `scada-tagd` checks heartbeats and retain files; written into the tag set (section 12). **In a tag set with a `retain_now` tag, `heartbeat_check_ms` must be at most 400 ms, so that a RETAIN_NOW change is on disk within 1 s: two checks plus a write of 200 ms fit in it, (1000 − 200) / 2** (tag database contract 12, D-62). A larger value is refused with "heartbeat_check_ms must be at most 400 in a tag set with a retain_now tag" (CF-1010). Every tree with an output or an area has `retain_now` tags (section 12.5), so in practice the limit always applies |
| `data_plane.retain_interval_ms` | 1,000 to 60,000 | 5,000 | Retain interval of `scada-tagd` (`--retain-interval-ms`, tag database contract 12). Not in the tag set |
| `data_plane.generation_change_limit` | duration, `1s` to `60s` | `5s` | Time limit of the coordinated restart (reference 5.5, 19.2) |
| `data_plane.processes.<process>.heartbeat_timeout_ms` | 1 to 600,000 | 3,000; 500 for a real-time process | Per process (section 12.2) |
| `data_plane.processes.<process>.control_attach_grace` | duration, `0s` to `600s` | `60s` | For a driver process and `io`: after the writer attaches to a generation, control counts as lost for an output only once `scada-control` has attached in that generation, an AUTO request for the output has been accepted in it, or this time has passed, whichever comes first (driver interface contract 8.13.2). It keeps the local default `{ action: safe, after: 0s }` from defeating `at_start: hold` and `on_generation_change: hold` |
| `data_plane.event_queue_capacity`, `data_plane.command_queue_capacity` | power of two, 16 to 1,048,576 | 1,024 | Capacity of each event queue and of each command and result queue (section 12.3) |
| `realtime.cpus` | list of CPU numbers | none | CPUs for every real-time thread of every process: control tasks and the `scada-io` scan (reference 4.3). A CPU the unit does not have is not an error: the threads then run without isolation and a system alarm is raised at start (reference 4.3), because the list depends on the hardware as the uids do |
| `realtime.io_priority` | 2 to 98 | 95 | `SCHED_FIFO` priority of the `scada-io` scan thread. It is above every control task (section 9.1), so that a task never waits for a scan that it preempts |

- Change ring capacities are not configured here: each owner's ring is sized
  from its own tag count (section 12.3).
- `heartbeat_check_ms`, the heartbeat timeouts and the capacities are in the
  tag set, so a change to them changes `config_hash` and restarts the data
  plane (section 12.7). The editor says so before the commit (D-26).
- Network, time and security changes need the confirm-or-revert step of
  reference 12.4.
- A `data_plane.processes` entry names one of the processes of section 12.2
  (CF-212 otherwise, at stage 3). One for a process the tree does not run
  (`io` without an `io` channel, `drv-<protocol>` without a channel of that
  protocol) has no effect and is CW-1017 at its key, at stage 6, so that a
  misspelt driver name does not silently keep the defaults (#136 c61.5,
  D-392).

## 4. Templates and device instances

With hundreds of devices, templates are the main configuration tool
(reference 12.2). A template describes one device type once. An instance in a
driver file gives a name, which is the prefix of its tags, the protocol's
device address, parameter values and overrides.

A hand-written template for a simple device is the form of reference 12.3,
with one key added (`bit_order` is not needed here: no point uses a bit):

```yaml
# templates/flow_meter_x.yaml
template: flow_meter_x
protocol: modbus
points:
  - name: flow
    address: { table: holding, register: 100, type: float32, word_order: big }
    unit: m3/h
    scale: { gain: 1.0, offset: 0.0 }
    poll_group: normal
    max_age: 5s
    logging: { policy: process_default, interval: 1s, raw_retention: 180d }
    alarms:
      - { type: high, limit: 450, deadband: 5, on_delay: 10s, priority: medium }
  - name: total
    address: { table: holding, register: 102, type: uint32 }
    unit: m3
    poll_group: slow
    kind: counter
    logging: counters
```

### 4.1 Common part and protocol part

Ruled by the product owner (X-8): option (b) of the survey, with room
for (a).

- A point has a **common part**, defined by this contract (section 4.7): its
  name, value type, kind, unit, enumeration, bits, alarms, logging, retain,
  poll group, ages, access, scaling and validity rules.
- A point has a **protocol part**, exactly one key, `address`. Its content is
  defined by the protocol's address schema (Annex A for Modbus, Annex B for
  `io`) and is opaque to the rest of this contract. `scada-conf` validates it
  against that schema and then runs the protocol's own `configure` on it
  (section 13.1).
- Channel and device objects follow the same rule: the framework keys of
  this contract and the protocol keys of the protocol's schema stand side by
  side in one object. The two key sets are disjoint, checked when the
  schemas are built; a key in neither is CF-201.
- The framework applies the common part to what the protocol decodes:
  exponent, scaling, invalid markers, bits, enumerations, counters, quality
  rules (driver interface contract). The protocol only reads and assembles
  the raw value.
- A template has at most one `protocol`. A template without `protocol` is a
  **base template**: common parts only, no `address`, no `read`, no
  `identify` (CF-421). A device type that speaks several protocols is a base
  template with the signals, and one template per protocol that `extends` it
  and adds the addresses, the scaling and the validity rules, which differ
  between protocols for the same signal. A protocol template removes the
  signals of its base that its protocol does not carry with its own
  `disable` (section 4.4).
- Room for (a): a later version may accept, in one template, a
  `bindings:` map from protocol name to a whole binding per point (address,
  scaling, invalid markers, quality rules). It is reserved (CF-210).

Reason: one protocol per template keeps the simple Modbus template of
reference 12.3 exactly as it is, and a base template already gives one place
for names, units, alarms and logging of a multi-protocol device.

### 4.2 Template keys

| Key | Type | Required, default | Meaning |
| --- | --- | --- | --- |
| `template` | identifier | required | Equals the file name |
| `description` | text | none | |
| `source` | map | none | Metadata, kept and shown, never interpreted: `document`, `revision`, `file`, `sha256`, `generated_by`, `min_protocol_version` (all text) |
| `extends` | template reference | none | Section 4.3 |
| `protocol` | protocol name | none: a base template | Section 4.1 |
| `params` | map of identifier to parameter | none | Section 4.4 |
| `defaults` | point object without `name` and `when` | none | Merged under every point (section 4.5, step 5). May hold a partial `address` (for example `word_order`) |
| `enums` | map of identifier to enumeration | none | Local value tables (section 5.5) |
| `points` | list of point objects | none | Section 4.7 |
| `repeat` | list of repeat blocks | none | Section 4.4 |
| `disable` | list of point names and name patterns | none | Points of the base templates that this template removes (section 4.4) |
| `bit_order` | `lsb0`, `msb0` | none; required as soon as a point uses a bit, a field or `bits` (CF-618) | How bits are numbered within a raw value. There is no default: devices say both, and a wrong guess reads a plausible wrong bit |
| `read` | protocol read rules | protocol default | Annex A.4 for Modbus |
| `functions` | protocol key | protocol default | Annex A.1 for Modbus: the functions the device type supports |
| `device_time` | as for a device (4.6) | `{ zone: utc, trust: unknown }` | How the device type's time values are read; an instance or an address may override it |
| `keepalive`, `idle_timeout` | as for a device (4.6) | none | Device type facts; an instance may override them |
| `identify` | list of identity checks | none | Section 4.8 |
| `on_mismatch` | `warn`, `refuse` | `refuse` | What an identity mismatch does (section 4.8) |
| `restart_indication` | list | none | How a restart of the device is recognised (section 4.9) |
| `health` | list of health rules | none | Section 4.9 |
| `symbol` | identifier | none | Default symbol, phase 8 |
| `session` | reserved | | Steps at connect and restart with secrets. Out of phase 2 (ruling O-9) |

### 4.3 `extends`

Decision D-71: a template may extend one other template (single parent), to
a depth of at most 4 parents. There is no other form of inclusion. A cycle
is CF-401.

- A base template may extend only a base template. A protocol template may
  extend a base template or a template of the same protocol (CF-421).
- What a child inherits, and how it changes it, is the merge order of section
  4.5.

Reason: a shared core of a device family and a protocol-free signal base are
both single inheritance. Composition from several parents would need an order
between unrelated parents and gives a point two origins; options that a
device has or not are parameters (`when`), not included templates.

### 4.4 Parameters, `when`, `disable`, `only` and `repeat`

```yaml
params:
  inputs:    { type: int, min: 1, max: 32, default: 16 }
  has_meter: { type: bool, default: false }
  options:   { type: set, values: [battery, meter] }
points:
  - name: meter.power
    when: "'meter' in options"
    address: { table: holding, register: 300, type: int32 }
repeat:
  - for: { n: "1..inputs" }
    points:
      - name: "pv{n}.voltage"
        address: { table: holding, register: "if(n <= 24, 1000 + 2 * (n - 1), 1400 + 2 * (n - 25))", type: int16 }
        scale: { divide_by: 10 }
        unit: V
```

- A **parameter** has a `type` (`int`, `number`, `bool`, `string`, `enum` with
  `values`, `set` with `values`), an optional `default`, `min` and `max`
  for numbers, and an optional `description` (text, section 2.1). An instance gives values in `params`. A parameter without a
  default and without a value is CF-411; a value of the wrong type or out of
  range is CF-412. A `set` value is a list of its `values`; `'meter' in
  options` is true when the string is in the list (section 5.6).
- `when` on a point, or on a repeat block, is a configuration expression of
  type BOOL. A point whose `when` is false does not exist: it creates no tag
  and is not read. Use it for options, cards, models and firmware variants,
  above all where an absent option reads as 0 instead of failing. `when` may
  not be given in `defaults` or `overrides` (CF-419), because presence is
  decided before they are merged.
- **`disable`** in a template, or in an instance, lists point names or name
  patterns to remove. A name or pattern that matches no point is CF-413, so
  that a typing error does not leave a point active.
- **`only`** in an instance, or in a template, lists the point names and
  name patterns to keep; every other point is removed. It is for large
  templates of which a site uses a few points, and for site-chosen maps
  where the instance places the points it uses (C-10 of the survey). In a
  template it keeps only the listed points of what the levels above gave,
  so that thirty instances of one site map share one list. `only` and
  `disable` in one instance, or in one template, are CF-207. An entry of
  `only` that matches nothing is CF-413.
- A **repeat block** has `for`, a map of one or two variables to ranges, an
  optional `when`, and `points`. A range is `"a..b"` (inclusive, integer
  expressions) or a list of integers and ranges, for irregular index sets:
  `[1, 2, "5..8"]`. A range whose end is below its start is empty, so
  `"25..inputs"` with `inputs` of 20 gives no point. Each range has at most
  65,536 values and two variables at most 65,536 pairs, checked from the
  bounds before anything is produced (CF-113). For two variables the points
  are produced for every pair, the first variable outermost. Inside the
  block, `{n}` in a point name is replaced by the value of `n`.
- Irregular address layouts (a run that continues at another base, a reserved
  register inside a run) are written with `if(...)` in the address
  expression, or as several repeat blocks with their own ranges.

### 4.5 Expansion and the merge order

Decision D-72. An instance is expanded into its final list of points in these
steps, in this order. Every merged value keeps the file and line it came
from, so an error names the instance and the template line (section 1.4).

1. **Chain.** The `extends` chain is resolved, from the root template down to
   the instance's template.
2. **Parameters.** The parameter declarations of the chain are collected
   (a child adds parameters, or changes the `default`, `min` or `max` of an
   inherited one, never its `type`, CF-415), and the instance's `params`
   replace the defaults.
3. **Levels.** For each template of the chain, from the root down:
   1. `defaults`, `read` and `enums` (by name; a child's table replaces the
      inherited table of the same name whole) are merged into what the
      levels above gave; so are `bit_order`, `functions`, `device_time`,
      `keepalive`, `idle_timeout`, `on_mismatch`;
   2. its `repeat` blocks are expanded: each produced point records the
      values of the block's variables, which stay bound to it for step 7.
      When a point produced at this level is merged into one an upper
      level produced (step 3.3), the two sets of bindings are joined; a
      variable bound to two different values is CF-422;
   3. its points, those written and those from `repeat`, are merged by name
      into the inherited points: a point of the same name is merged into the
      inherited one, the child's keys winning; a new name is added. Two
      points of one name within one level are CF-416;
   4. its `disable` removes inherited points, or its `only` keeps only the
      points it matches (a template's own points included);
   5. `identify`, `health` and `restart_indication`: a level that gives the
      key replaces the inherited list whole.
4. **Presence.** Every point whose `when` is false is removed (a `when` is
   evaluated here, with the parameters and the point's variables), then
   every point the instance's `disable` matches, or every point its `only`
   does not match.
5. **Defaults.** The template's `defaults`, merged with the instance's
   `defaults` (instance winning), are merged under every point: a key the
   point gives wins.
6. **Overrides.** The instance's `overrides` (a map from point name to a
   partial point) are merged into the points, the override winning. An
   override of a point that does not exist, or that step 4 removed, is
   CF-413. The instance's `identify` entries are appended to the template's
   (a serial number is an instance fact).
7. **Evaluation.** Every remaining configuration expression of a point is
   evaluated, wherever it came from (the template, `defaults`, an override),
   with the parameters and the variables bound to that point. A point that
   no `repeat` produced has no variables.
8. **Prefix.** Each point's tag name becomes `<device name>.<point name>`;
   its bits get theirs (section 5.4). Names are checked (CF-402, CF-403).
9. **Validation** of the expanded tree, with every rule of section 10.

**How two values merge.**

- Two maps are merged key by key, recursively; any other value (a scalar, a
  list) replaces the one before it whole, so that the result does not depend
  on positions in two files. An alarm list of a point is therefore replaced
  whole by an override that gives `alarms`.
- **Exclusive groups.** Some keys exclude each other. Giving one key of such
  a group removes the inherited keys of the same group, so that an
  override can change form:

  | Group | Keys |
  | --- | --- |
  | Scaling | `gain`, `divide_by` (in `scale`) |
  | Bit selection (an address) | `bit`, `field`, the shapes of a double point (`on`, `off`, `fault`) |
  | Register (Modbus address) | `register`, `parts` |
  | Write encoding (Modbus `write`) | `value`, `values`, `on` and `off`, `mask` |
  | Invalid action | `bad`, `keep_last`, `substitute` (as values of `on_invalid` or `action`) |
  | Feedback | the forms of `feedback`, and `no_feedback` |

- **Replacing a map whole.** A map given in a later level, a default or an
  override may hold `replace: true`; it then replaces the inherited map
  instead of merging into it, and the key `replace` itself is dropped. For
  example `overrides: { ia: { address: { replace: true, table: input,
  register: 3, type: int16 } } }`. `replace` is a reserved key name in every
  map of a point.
- There is no way to delete a single key other than these two; points are
  removed by `when`, `disable` and `only`.

An instance that names no template gives `points` directly (reference 12.1,
"or lists its points"); steps 1 to 3 are then empty, and `params`, `disable`
and `only` are refused (CF-201). An instance may give `points` and a
template together: its points are added after step 6 and a name that already
exists is CF-416.

### 4.6 Channel files and device instances

```yaml
# drivers/modbus/line1.yaml
channel:
  name: line1
  type: rtu
  device: /dev/serial/by-path/platform-serial1
  baud: 19200
  parity: even
  poll_groups:
    fast:   { period: 200ms, priority: 1 }
    normal: { period: 1s,    priority: 2 }
    slow:   { period: 10s,   priority: 3 }
devices:
  - { name: ps1.fm1, template: flow_meter_x, unit_id: 11, timeout: 300ms, retries: 2 }
  - { name: ps1.fm2, template: flow_meter_x, unit_id: 12, timeout: 300ms, retries: 2 }
```

Framework keys of a channel (the protocol's keys are in its schema):

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `name` | identifier | required | Equals the file name; unique across the unit |
| `enabled` | bool | `true` | A disabled channel is not connected. Its tags and system tags stay in the tag set (BAD, NOT_INIT, diagnostics with state 0), so that enabling or disabling it is a live change and references to its tags stay valid. The same holds for a disabled device |
| `role` | `connect`, `listen` | `connect` | Who opens the connection. `listen` is reserved (ruling X-2). Both are the client or master role of reference 6.4 |
| `poll_groups` | map of poll group name to `{ period, priority }` | `fast` 200 ms, `normal` 1 s, `slow` 10 s, priorities 1, 2, 3 | Reference 6.2. `period` 10 ms to 1 d; `priority` 1 (highest) to 16. A poll group is not real-time by its name: no protocol driver is real-time in phase 2 (section 12.2) |
| `min_request_interval` | duration, `0s` to `60s` | `0s` | Pacing of the channel: least time between two requests on it |
| `min_write_interval` | duration, `0s` to `60s` | `0s` | Least time between two writes on the channel (a gateway that limits writes for all its devices); a device's own interval applies as well |
| `reconnect` | `{ min, max }` durations, `100ms` to `10m` | `{ min: 1s, max: 30s }` | Reconnect back-off after a connection failure, doubling from `min` to `max`. It starts again from `min` after the first valid answer, not after a connect |
| `max_pending_writes` | 1 to 256 | 16 | Write requests the channel holds in its own order queue; one more is answered `BUSY` (driver interface contract) |
| `lost_after_timeouts` | 1 to 10 | 3 | `tcp` channels only; on `rtu_over_tcp` a read time-out never closes the connection. The rule is the driver interface contract's (7.3), quoted word for word: "The worker keeps one run per connection. A read request that times out after its retries (a planned read of a poll group or a keep-alive) adds one to the run and records its unit id; identity reads and `READ_NOW` neither add to the run nor reset it. A probe of a demoted or refusing device counts exactly where its time-out would: while no unit id is eligible (below), a probe that ends with no byte of an answer by its time-out adds one, and a probe answered, with data or by a gateway's exception, empties the run and is the connection's valid answer for the `reconnect` back-off (below); while some unit id is eligible, a probe neither adds to the run, nor empties it, nor counts for the back-off (D-375, which amends D-140 R10; 0.52). Any other valid answer from any unit (a poll's, a keep-alive's, a write's), an exception answer included, empties the run (#136 D-15). The eligible unit ids are those of the channel that have at least one device with at least one poll group in state `RUNNING`, or `INITIALISING` with no identity check pending (3.6): a device whose check is pending sends only identity reads, which add nothing to the run (#136 c34.3; D-147, S8). So on a `tcp` channel whose devices all have a check pending the run never loses the connection: their failed identity reads demote them (7.4), and a dead path ends by `TCP_USER_TIMEOUT`. After each addition, and before the timed-out device's own demotion count is applied, the connection is lost when the run holds at least `lost_after_timeouts` requests and its unit ids include every eligible unit id (with none eligible, the run's length alone decides; #136 D-10, D-139). A reconnect empties the run; a second close before any valid answer reconnects with the `reconnect` back-off, not at once." A write time-out, a read time-out on a `side_effect` range, or a frame the kernel does not take whole, closes the connection at once whatever this key says (same section). Ruled by the product owner (R-15 and R-17 of the driver interface contract) |
| `change_ring_capacity` | power of two, 1,024 to 1,048,576 | computed (section 12.3) | Override of the computed ring size of the channel's owner, for channels whose changes come in bursts. At least twice the owner's tags (CF-1003) |
| `process_group` | reserved | | Several driver processes for one protocol (ruling O-3) |

Framework keys of a device instance:

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `name` | device name | required | Prefix of every tag of the device; unique across the unit |
| `template` | template reference | none | Section 4.5 |
| `params`, `defaults`, `overrides`, `disable`, `only`, `points` | | none | Sections 4.4, 4.5 |
| `enabled` | bool | `true` | As for a channel |
| `timeout` | duration, `10ms` to `60s` | `1s` | Section 4.11 |
| `write_timeout` | duration, `10ms` to `60s` | `timeout` | Section 4.11; the channel's stop budget, which it sets, is at most 62 s (CF-645) |
| `write_timeout_per_value` | duration, `0s` to `10s` | `0s` | Added to `write_timeout` for each value written, for devices whose write time grows with the number of values |
| `retries` | 0 to 10 | 2 | Retries of a read that timed out, or on a serial framing (`rtu`, `rtu_over_tcp`) of one whose answer was broken; a probe and a `READ_NOW` are never retried. A write is never retried (driver interface contract 7.1) |
| `busy_retries` | 0 to 10 | 3 | Times a read answered "busy" is tried again at later turns before it counts as failed. Reads only: a write answered busy is refused `BUSY` and never sent again by the driver (driver interface contract) |
| `demote_after` | 1 to 100 | 3 | Consecutive failed transactions before the device is demoted (reference 6.2). A read whose retries all failed counts once; "busy", a sentinel answer and failures within `startup_grace` do not count |
| `backoff` | duration, `1s` to `1h` | `10s` | First retry period of a demoted device; it doubles at each failed probe up to `backoff_max`. A demotion that follows a probe's recovery with no answered poll in between doubles it too; only an answered poll resets it to `backoff` (driver interface contract 7.4) |
| `backoff_max` | duration, `1s` to `1h` | `300s` | Largest retry period of a demoted device |
| `startup_grace` | duration, `0s` to `10m` | `0s` | After a connect or a detected restart, time-outs in this time do not count toward demotion |
| `min_request_interval` | duration, `0s` to `60s` | `0s` | Pacing of the device: least time between two requests to it, on top of the channel's |
| `min_write_interval` | duration, `0s` to `60s` | `0s` | Least time between two writes to the device |
| `max_values_per_request` | 1 to 65,535 | protocol limit | Most values one read or write may carry. A value is one point's raw value. A protocol's own limits (Modbus `read.max_registers`) apply as well; the smaller wins |
| `keepalive` | duration, `1s` to `1h`, or `off` | the template's, else `off` | Send a protocol request to the device when no request has gone to it for this long, for devices that close idle sessions. A protocol request, never a TCP keep-alive probe, because devices count requests, not probes, for their idle timers |
| `idle_timeout` | duration | the template's, else none | The device's own idle time-out, as its documentation states it; informative, used by CW-607 |
| `acquisition` | `poll`, `report` | `poll` | `report` is reserved for the report-driven protocols of phase 9; their report settings are protocol keys |
| `device_time` | `{ zone: utc \| local, tz, trust: unknown \| synced }` | the template's | How the device's time values are read (below) |
| `time_sync` | `{ mode: none }` | `none` | Who sets the device's clock. Other modes (`on_connect`, `periodic` with `period`) are reserved (ruling X-12); the device must never be set from a unit whose own time is not synchronised |
| `on_mismatch` | `warn`, `refuse` | the template's | Section 4.8 |
| `identify` | list | appended to the template's | Section 4.8 |

- Several devices may share one connection; each has its own time-out,
  retries and demotion (driver interface contract).
- How several devices on one channel may share or split a device address is
  the protocol's rule (Annex A.3 for Modbus).
- **Device time.** `device_time` may also be given in an address, for a
  device that keeps some time values in UTC and others in local time.
  `zone: local` needs `tz`, an IANA zone; the driver converts to UTC. A local
  time in the hour that is repeated at the end of summer time is read with
  the earlier offset (the first occurrence) and marked TIME_UNCERTAIN; one in
  the hour that is skipped at its start is moved forward by the offset change
  and marked TIME_UNCERTAIN. `trust: unknown` (the default) means the unit
  cannot tell whether the device's clock is set: its time values are
  written with TIME_UNCERTAIN. `trust: synced` declares that the site keeps
  the device's clock synchronised.

### 4.7 Point keys

The keys of the common part. Keys that apply only to some kinds are marked.

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `name` | point name | required | |
| `value_type` | `bool`, `int64`, `uint64`, `float64`, `string` | derived (below) | Type of the tag |
| `kind` | `plain`, `counter`, `double_point` | `plain` | Section 5.3 |
| `description`, `label`, `unit` | text | none | `label`: section 2.1 |
| `range` | `[min, max]` numbers | none | Engineering range: percentage deadbands, display |
| `raw_range` | `[min, max]` numbers | none | A raw value outside it is written UNCERTAIN with OUT_OF_RANGE, for devices that saturate without saying so |
| `access` | `ro`, `rw`, `wo` | `ro` | `rw` and `wo` may be the target of an output (section 7.2). A `wo` point is never read; its tag shows the last value written (driver interface contract) |
| `storage` | `volatile`, `nvm` | required for `rw` and `wo` (CF-619) | `nvm`: a write goes to the device's non-volatile memory, whose write count is limited. There is no default, because devices rarely say which of their registers go to flash, and a wrong `volatile` lets a program wear it out |
| `write_limits` | `{ min_interval, max_per_day }` | none; for `nvm`, `{ min_interval: 1h, max_per_day: 10 }` | Writes beyond them are refused by the driver framework, whatever their source; a write counts when its first byte is sent. `max_per_day` is 0 to 100,000; a larger value is CF-204 (0.30) |
| `dangerous` | bool | `false` | Writing it has effects beyond the point (a reset that acts for every master, a factory reset, a test function). Section 7.2 |
| `invert` | bool | `false` | For a BOOL point: the device's 1 is `false`. Applied on read and on write. Not with an explicit write encoding (A.5): an output whose target has both is CF-646 at stage 7 (0.31). Not on a point of a scada-io channel (annex B): `invert: true` there is CF-672, and the line's inversion is `active_low` (B.2; 0.59) |
| `poll_group` | poll group reference | `normal` | |
| `max_age` | duration, `10ms` to `1d` | 3 times the poll group period | Beyond it the tag gets STALE (reference 6.2). For reported points the meaning is that of the driver interface contract. A point is COMM_FAIL only once its unit has been asked and has not answered; on a line or connection shared by many units that can take a long time after a common failure (driver interface 6.2 and 7.3: about `E` x `timeout` for `E` units, 102 s for 100 units with the defaults), so set it on every point that matters, with a `timeout` near the line's real latency and fewer units per line or connection (D-138, D-290) |
| `update_period` | duration | none | How often the device itself refreshes the value; for validation only (CF-611) |
| `scale` | `{ gain, offset }` or `{ divide_by, offset }` | none | Below |
| `exponent_from` | `{ point, direction: multiply \| divide }` | none | Below; the exponent point is a companion (CF-612) |
| `invalid_values` | list of entries | the template's `defaults` | Raw patterns that mean "no value" (below) |
| `on_invalid` | `bad`, `keep_last`, `{ substitute: <value> }` | `bad` | What an invalid raw value gives (below) |
| `quality_from` | list of quality rules | none | Quality from status bits (below); each point named is a companion |
| `source_time_from` | point reference | none | The point whose value (a time, section A.2) is the source time of this one; a companion |
| `bits` | map of bit number to a bit definition | none | Section 5.4 |
| `tag` | bool | `true` | `false`: the point creates no tag of its own, only its bits or its role as a companion |
| `enum` | enumeration reference or inline map | none | Section 5.5 |
| `counter` | counter rules | none (`kind: counter` only) | Section 5.3 |
| `states` | map | (`kind: double_point` only) | Section 5.3 |
| `when` | configuration expression | `true` | Section 4.4 |
| `alarms` | list of alarms | none | Section 8 |
| `logging` | logging settings | not logged | Section 6 |
| `retain`, `retain_max_age` | | `false`, none | Section 5.2 |
| `address` | the protocol's address | required in a protocol template once expanded (CF-417) | Annexes A and B |

Whether reading a point changes the device (clears a flag, moves a pointer)
is a property of the registers it is read from, not of the point. It is
declared on register ranges in the protocol's read rules (Annex A.4), so that
every point decoded from such a register is served by the same single read.

**Derived value type** (when `value_type` is not given): a bit, a coil or a
`bool` raw type gives `bool`; an integer raw type without `scale` and
`exponent_from`, or with a `gain` and `offset` both written as integers
(section 1.2), gives `int64` (`uint64` for an unsigned raw type of 64 bits);
any other scaling and any floating raw type gives `float64`; a string raw
type gives `string`; a device time (`epoch`, `datetime`: INT64 ns UTC, A.2)
gives `int64` (D-398); `mod10k` gives `int64`, whatever its `count` (its
value is at most 10^16 − 1; D-398); `kind: double_point` and `enum` give
`int64`, and a written `value_type` on them is `int64` too (CF-504;
D-393). A FLOAT64
holds integers exactly up to 2^53; a 64-bit counter scaled by a fraction is
written as a raw integer point plus a virtual tag. A `value_type` that cannot
hold the raw type is CF-504; which hold which (D-396):

| Raw type | `bool` | `int64` | `uint64` | `float64` | `string` |
|---|---|---|---|---|---|
| `bool` | yes | yes (0, 1) | yes (0, 1) | yes | no |
| `int8` to `int64` | no | yes | without a scale, no | yes | no |
| `uint8` to `uint32` | no | yes | yes | yes | no |
| `uint64` | no | without a scale, no | yes | yes | no |
| `float32`, `float64` | no | no, but for a code (D-134) | no, but for a code | yes | no |
| `string`, `bytes` | no | no | no | no | yes |
| `mod10k` | no | yes | yes | yes | no |
| `epoch`, `datetime` | no | yes | no | no | no |

"Without a scale" is the raw range, of the type or of its `field` (a signed
type's field is sign-extended, so it can be negative): with a scale, raw ×
gain + offset must fit instead (CF-516), and a value at run time that does
not fit is BAD with OVERFLOW. `float64` holds integers exactly up to 2^53
only: an `int64` or `uint64` raw, or a `mod10k` of `count: 4`, beyond it is
rounded.

**Scaling.** The engineering value is computed from the raw value in this
order, in binary64 unless every step stays an integer:

1. Exponent: with `exponent_from`, e is the raw integer value of the
   exponent point, from −20 to 20. `multiply` gives raw × 10^e, `divide`
   gives raw ÷ 10^e. A negative power is applied as a division by the exact
   integer 10^|e| (exact in binary64 up to 10^22), never as a multiplication
   by an inexact 10^−|e|. An exponent outside the range, or invalid, makes
   the value BAD.
2. Scale: `{ gain, offset }` gives x × gain + offset; `{ divide_by, offset }`
   gives x ÷ divide_by + offset. `gain` and `offset` are numbers or
   configuration expressions; `divide_by` is a positive integer or an
   expression giving one. Multiplication and addition are two operations,
   never fused, so that x86-64 and ARM64 give the same bits (D-98, the driver
   interface contract's decision; ruling R-7 there).
3. With an integer value type, the computation is in INT64 or UINT64,
   checked: a result that does not fit is written BAD with OVERFLOW. A
   `gain` for which the raw type's whole range times the gain cannot fit
   the value type is CF-516.

**An integer value type needs an integer scaling.** A `value_type` of
`int64` or `uint64`, given or derived, takes no `scale`, or a `gain` and an
`offset` written as integers (section 1.2; an absent `gain` counts as 1 and
an absent `offset` as 0). `divide_by: 1` and an absent `divide_by` are
integer scalings. A `divide_by` above 1, a `gain` or `offset`
written as a decimal, and `exponent_from` are refused with it (CF-517), at
stage 3 when the keys are in one point object and at stage 5 when merging
brought them together (section 4.5). For an integer value type, read and
write are then exact inverses: a read gives raw × gain + offset, checked; a
write gives (v − offset) ÷ gain, which must divide exactly, else it is
refused (section 7.2). Every non-integer scaling gives `float64`, as the
derived value type above says.

The inverse, for written values, is in section 7.2.

**Non-finite values.** A floating raw value that is NaN or infinite and
matches no invalid marker is written BAD with OUT_OF_RANGE, and counted.

**Invalid values.** An entry is `{ raw: <pattern>, action, flags, reason }`.

- `raw` is compared with the value's bit pattern after the protocol has
  assembled it (after byte order, word order and `parts`), before any
  numeric interpretation, exponent or scaling. It is a raw pattern (section
  2.3): a float32 marker is written as its 32-bit pattern (`0x7F800000`, or
  `0x80000000` for −0.0), a marker of an `int32` as `0x80000000` or
  `-2147483648`. The string `nan` matches any NaN of a floating raw type.
- `action` is `bad`, `keep_last` or `{ substitute: <value> }`, default the
  point's `on_invalid`. `bad` writes the tag BAD, with no COMM_FAIL, the
  `flags` given (any of OUT_OF_RANGE, OVERFLOW, BLOCKED, TEST), and does not
  count toward demotion. `keep_last` keeps the last valid value with
  UNCERTAIN and STALE, not SUBSTITUTED: it is a value that was not
  refreshed. Once `max_age` has passed since that value was read, the tag is
  BAD with STALE. `keep_last` needs `max_age` on the point (CF-640).
  `substitute` writes the value with UNCERTAIN and SUBSTITUTED. SUBSTITUTED
  here means "substituted by configuration"; the HMI must not show it as
  "entered by an operator" (tag database contract 1.1, section 6, which
  gives the flag this wider meaning; ruling R-6 of the driver interface
  contract). A consumer tells an operator's entry from the other
  meanings by its journal record, not by the flag. There is no `uncertain`
  action (C-29 of the survey): a marker means the device has no value;
  `substitute` gives a stand-in with UNCERTAIN where one is known.
- Two forms are accepted. In a point, `invalid_values` is a list of entries;
  a bare pattern stands for `{ raw: <pattern> }`. In a template's or an
  instance's `defaults`, it is a map from raw type to a list
  (`{ uint16: [0xFFFF], float32: [nan] }`), applied to every point of that
  raw type. A point's own list replaces the default whole, and
  `invalid_values: []` turns it off. There is no system-wide default: a
  pattern that is a marker on one device is a valid value on another.

**Quality rules.** An entry of `quality_from` is
`{ point, bit | field, map }`: the value of `point` (another point of the
template, or `self` for the point's own raw word), or of the given bit or
bit field (`field: [lo, hi]`) of it, is looked up in `map`, whose values are
`good`, `uncertain`, `bad`, or a list of one of these and flags; `default`
covers values not listed. The worst result of all rules and of the value's
own checks is the tag's quality.

**Companions.** A point named by `exponent_from`, `quality_from` or
`source_time_from` is a companion. It must be in the same poll group as the
point that uses it, and the driver reads it in the same scan, before or
directly after that point (CF-612). It may be far from the point in the
device's address space.

```yaml
- name: temp1
  address: { table: input, register: 40, type: int16 }
  scale: { divide_by: 10 }
  invalid_values: [ { raw: 0x7FFF, flags: [OUT_OF_RANGE], reason: "sensor open" } ]
  quality_from: [ { point: status1, field: [8, 11], map: { 0: good, 5: [bad, TEST], default: bad } } ]
```

### 4.8 Identity checks

`identify` is a list of checks made by the driver after connecting and after a
detected restart, before the device's values are published (driver interface
contract). Each check is `{ address | point, equals | in | range | pattern }`:
the value read at `address` (protocol address, read once, not a tag) or the
value of a `point` is compared with a value, a list, `[min, max]` or a text
pattern (section 2.5). The values may be configuration expressions, so that
a count parameter can be checked against the device's own count register.
An address used by a check must not lie in a side-effect range (Annex A.4).
With `on_mismatch: refuse` a failed check puts the device in "configuration
mismatch": its tags read BAD and it is not written. With `warn` the device
runs and the mismatch is a diagnostic and a system alarm. The default is
`refuse`, because a template applied to the wrong variant reads plausible
numbers from the wrong registers.

### 4.9 Health rules and restart indications

`health` is a list of `{ point, good_when, applies_to, comm_fail }`: when the
value of `point` is not `good_when` (a value, a list, or `{ field, equals }`),
the tags in `applies_to` (`all`, or a list of point names and patterns) are
written BAD; with `comm_fail: true` they also get COMM_FAIL. Use
`comm_fail: true` for a device that is lost behind a gateway, `false` for a
device that reports a fault of its own. The health point must be in the same
poll group as the points it applies to, and is read first in the scan
(CF-612). A health point that is itself BAD, or older than its `max_age`,
counts as "not good".

At most 16 health rules may apply to any one point (ruled by the product
owner, 2026-12-01), so that the rules a driver compiles per point stay
bounded. A rule applies to the points its `applies_to` names, whatever
their access or poll group, the write-only points and the health point
itself included: `all` to every point of the device, a name to that point,
a pattern to every point of the device it matches. A point that one rule
names more than once counts once. A 17th rule for a point is CF-617, once
per device, at the `applies_to` of that rule, for the first point by name
that it takes past 16.

`restart_indication` is a list of `{ point, rule }`, where `rule` is
`decreases` (a run-time or uptime counter going back), `changes` (an identity
or boot counter), or `{ equals: <value> }` (a power-up flag). When one holds,
the driver treats the device as restarted (driver interface contract 7.6).
`decreases` fires on every decrease, a counter's wrap included: one false
restart per wrap period, with the effects of 7.6: one more identity check,
and `startup_grace` re-armed at most once per full poll period.

### 4.10 Shared keys and defaults

Decision D-102. The keys below are read by the driver framework or a protocol, whose
behaviour the driver interface contract defines. Their names, types,
defaults and ranges are those of this contract; the driver interface
contract cites them and gives no default of its own.

| Key | Where | Default | Behaviour defined in |
| --- | --- | --- | --- |
| `timeout`, `write_timeout`, `write_timeout_per_value` | device | 1 s, `timeout`, 0 s | Section 4.11 here; driver interface, failure handling |
| `retries`, `busy_retries` | device | 2, 3 | Driver interface, failure handling |
| `demote_after`, `backoff`, `backoff_max` | device | 3, 10 s, 300 s | Driver interface, demotion |
| `startup_grace` | device | 0 s | Driver interface, demotion |
| `reconnect`, `lost_after_timeouts` | channel | 1 s to 30 s; 3 | Driver interface, connection loss |
| `connect_timeout` | channel (Modbus `tcp`, `rtu_over_tcp`) | 3 s | Annex A.1 |
| `min_request_interval`, `min_write_interval` | channel and device | 0 s | Driver interface, pacing |
| `max_values_per_request` | device | protocol limit | Driver interface, block planning |
| `max_pending_writes` | channel | 16 | Driver interface, threads |
| `keepalive`, `idle_timeout` | template, device | off, none | Driver interface, keep-alive |
| `poll_groups`, `poll_group`, `max_age`, `update_period` | channel, point | section 4.6, 4.7 | Driver interface, scheduling and staleness |
| `acquisition` | device | `poll` | Driver interface (reported points, phase 9) |
| `device_time`, `time_sync` | template, device, address | UTC, `unknown`; `none` | Driver interface, time of a sample |
| `identify`, `on_mismatch` | template, device | none, `refuse` | Driver interface, identity |
| `restart_indication` | template | none | Driver interface, device restart |
| `health` | template | none | Driver interface, companions and health |
| `bit_order` | template | none, required with bits | Annex A.2 |
| `functions` | template, device | the protocol's set | Annex A.1 |
| `read` (ranges, limits) | template, device | Annex A.4 | Driver interface, block planning and side effects |
| `scale`, `exponent_from`, `invalid_values`, `on_invalid`, `raw_range`, `quality_from`, `source_time_from`, `bits`, `enum`, `counter`, `states`, `invert` | point | section 4.7 | Driver interface, samples (the framework applies them after decode) |
| `access`, `storage`, `write_limits`, `dangerous` | point | `ro`; required; none; `false` | Section 7.2 here; driver interface, write requests |
| Output keys (`kind`, `sbo`, `select_timeout`, `native_select`, `limits`, `refresh`, `on_shutdown`, `on_control_loss` with its `latch_*` keys, `on_generation_change`, `safe_state`, `failsafe_retry`, `failsafe_max_refusals`, `feedback`, `termination_timeout`) | output | section 7.2 | Driver interface, write requests; reference 8 (`scada-cmd`, phase 5) |
| `change_ring_capacity` | channel | computed | Section 12.3 |
| `enabled` | channel, device | `true` | Driver interface, reload |

### 4.11 What a time-out measures

**`timeout`** is the time from the end of the request on the wire to the
first byte of the answer. How the driver turns it into deadlines is the
driver interface contract's (timeouts and the frame time), stated once
there: a request with no first byte by its end on the wire plus `timeout`
has timed out; after the first byte, the expected answer has its frame time
at the channel's character format plus a margin of the larger of 3.5
characters and 20 ms, and on `rtu_over_tcp` the `timeout` (or the write's)
when that is longer (D-372). On a TCP channel the line time is zero; on
`rtu_over_tcp` the serial line behind the gateway is not seen by the
driver, so the `timeout` given must cover the gateway's time on its line.
**`write_timeout`** is the same for a write, plus `write_timeout_per_value`
for each value written.

**The stop budget of a channel** (driver interface contract 10; D-286): at
an orderly stop the driver completes the writes in flight. The budget is
2 s, plus each unit's longest write list of more than one step (the units'
lists are completed in turn), plus the channel's longest single write (one
at most is on the wire), each step its whole wait as above after the
channel's and the device's pacing, and each list or write at most the
60 s lifetime of an order. A channel whose stop budget exceeds 62 s is
refused (CF-645, the check mode of section 13.1, step 7), naming the
channel, the parts and the budget: lower `write_timeout` or split the
channel, so that an orderly shutdown ends within the driver unit's stop
time of 65 s. On `rtu_over_tcp` the rest of a forwarded answer has the
time-out again, so each step counts its `write_timeout` twice, and the
message says so (D-372). A channel whose writes are all single steps, as
every Modbus write is, stays within 62 s. A disabled channel, and an `io`
channel, have no stop budget.

Warning CW-608 is given when the requests of a poll group, with their line
times and the pacing, cannot be served within the group's period
(section 10.6).
## 5. Tags and expressions

Every tag of the unit is one of these, and each has exactly one owner
(reference 5.4; section 12.4 gives the owners):

| Kind | Defined in | Written by |
| --- | --- | --- |
| Point tag | A point of a device (section 4) | The driver channel |
| Internal tag | `tags/*.yaml`, `type: internal` | The control task that writes it |
| Manual tag | `tags/*.yaml`, `type: manual` | `scada-cmd`, on an operator's entry |
| Virtual tag | `tags/*.yaml`, `type: virtual` | The control task named in it (reference 7.6) |
| Generated tag | Section 12.5 (outputs, areas, alarms, interlocks, parameters, system tags) | The service it belongs to |

### 5.1 Tag files

```yaml
# tags/site.yaml
tags:
  - name: site.pv.total_power
    type: virtual
    expr: sum("ps1.inv*.power")
    unit: kW
    task: normal
    quality: ignore_bad
    logging: process_default
  - name: site.net_power
    type: virtual
    expr: site.pv.total_power - site.load.power
    unit: kW
    logging: { policy: process_default, interval: 1s }
  - name: ps1.tank.level_sp
    type: manual
    value_type: float64
    area: ps1
    limits: { min: 0, max: 5 }
    initial: 2.5
    retain: true
```

Keys of every tag in `tags/*.yaml`:

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `name` | tag name | required | |
| `type` | `internal`, `manual`, `virtual` | required | As in reference 12.3 |
| `value_type` | as for points | required for `internal` and `manual`; derived from `expr` for `virtual` | |
| `kind` | `plain`, `counter` | `plain` | Section 5.3 |
| `description`, `unit`, `range`, `enum` | | none | As for points |
| `area` | area reference | none; required for `manual` | Permissions and grouping |
| `alarms`, `logging` | | none, not logged | Sections 8, 6 |
| `retain` | bool | `true` for `manual` other than STRING, else `false` | Section 5.2 |
| `retain_now` | bool | `false` | `internal` and `manual` only; needs `retain` (CF-506) |
| `retain_max_age` | duration | none | Section 5.2 |

Keys of one kind only:

| Key | Kind | Meaning |
| --- | --- | --- |
| `task` | `internal`, `virtual` | The owning task. Default for `virtual`: `normal`. For `internal`: the task of the program that writes it; given, it must agree (CF-905) |
| `expr` | `virtual` | Expression (section 5.6), required |
| `quality` | `virtual` | `worst` (default) or `ignore_bad` (reference 7.6) |
| `limits` | `manual` | `{ min, max }`: an entry outside is refused by `scada-cmd` |
| `initial` | `manual`, `internal` | Value written when no retained value is restored; without it the tag stays BAD, NOT_INIT until written |

### 5.2 Retained values and their age

- `retain: true` makes the tag RETAIN in the tag set (tag database contract
  12). A STRING tag cannot be retained (CF-507, at `retain: true`), so a
  manual STRING tag without `retain` is not retained. `retain_now` adds
  RETAIN_NOW and needs `retain` (CF-506).
- `retain_max_age` (#89) is an optional bound on the age of a restored value,
  a duration from `5m` to `3650d`, unset by default; a smaller or larger one
  is CF-204. It needs `retain`
  (CF-506). A restored value older than the bound, or whose age is unknown
  (tag database contract 12: another boot without a synchronised clock),
  is restored as BAD with RESTORED, the value kept, so that a reader sees
  it and does not act on it. Within the bound the restore is as today,
  UNCERTAIN with RESTORED. The age is the downtime of the owner's
  process: the time since `scada-tagd` last saw it alive, at most the alive
  period P = 60 s plus one check older than the truth, and up to the
  process's heartbeat timeout (3 s by default) younger; for a value that
  moved to another owner, the age of the file it came from (tag database
  contract 1.2, section 12, "What a bound judges" and "Limits of the alive
  stamp"). The floor of 5 minutes is 5 P, below which that error is a large
  part of the bound.
- The bound is refused (CF-508) on the tags whose restore must never be lost
  to a clock: output mode tags, area authority tags, alarm state and
  shelving tags (all generated, section 12.5), and any tag of
  `kind: counter`.
- The bound is not part of the tag set and not in `config_hash` (D-74). It is
  given to the owner's library at attach, which applies it while it restores,
  before the region is set `ready`, so that no reader sees the old value as
  UNCERTAIN first. A change of the bound alone needs no generation change; it
  applies at the next restore.
- **Depends on the owning service (#101).** Tag database contract 1.1
  (#151) specifies the attach function that carries the bounds
  (`scada_tag_attach_retain`) and the restore rule, and 1.2 (#89) the age
  they judge; the library implements both. Until the service that owns a
  tag passes its bounds at attach (#101), `retain_max_age` is validated
  but has no effect, and `scada-conf` warns (CW-510).
- **A unit without a time source** (`time.sync.mode: none`, section 3). The
  age of a value last seen in another boot is then unknown, so after a
  power cut or a reboot every value with a bound restores BAD, however
  short the downtime. A restart of a service within one boot is judged by
  CLOCK_BOOTTIME and is not affected (tag database contract 3, 12).
  `scada-conf` warns at each `retain_max_age` on such a unit (CW-511),
  beside CW-510 (#136 c58.3, D-378).

### 5.3 Counters and double points

- `kind: counter` marks a value that only counts up. `counter` gives
  `limit` (the largest raw value: the device wraps to 0 or stops there),
  `at_limit` (`wrap` or `saturate`, default `wrap`), and `on_decrease`
  (`accept`, `hold`, `reset`, default `accept`).
  - The tag holds the device's value; the driver keeps no running total
    across a wrap (a totaliser in logic or the historian does that).
  - A **wrap** is a decrease from at least `limit / 2` to below `limit / 2`
    with `at_limit: wrap`: the new value is written with no flag.
  - A **saturation** is a value equal to `limit` with `at_limit: saturate`:
    written with OVERFLOW until the value changes.
  - Any other decrease follows `on_decrease`: `accept` writes the smaller
    value; `hold` keeps the last value with UNCERTAIN until the counter
    passes it again (for a device that steps back after a power cut);
    `reset` writes the value and records a counter reset in the journal.
  - `logging: counters` in reference 12.3 is a policy name like any other.
- `kind: double_point` is a position with an INT64 tag that every driver
  writes with the same codes, so that `scada-cmd`, alarms and screens need
  one coding: `0` intermediate, `1` open or off, `2` closed or on, `3`
  faulty. The value 3 is written, with quality BAD, so that a screen shows
  "faulty" and not "no data"; `0` stays GOOD, so a travelling switch is not
  a fault. The protocol's address gives two bits, three bits (on, off and a
  fault bit), two coils, a 2-bit field or an integer (Annex A.2); `states`
  maps the device's raw codes onto the four codes, because devices code the
  same position differently. A map is required for the field and integer
  shapes (CF-613).

### 5.4 Bits

`bits` on an integer point creates one BOOL tag per named bit, from the one
read of the word. Only the bits named exist, so an alarm word of 16 bits with
three used bits gives three tags, not sixteen.

```yaml
- name: alarm_word1
  address: { table: holding, register: 50, type: uint16 }
  tag: false
  bits:
    0: { name: overtemp, alarms: [ { type: state, alarm_on: true, priority: high } ] }
    3: { name: fan_fault }
    7: { name: door_closed, invert: true }
```

A bit definition is a name (point-name grammar; the tag is `<device>.<name>`,
so a bit's name is unique among the device's points, CF-416) or a map with `name`, `invert`, `description`,
`alarms`, `logging`, `retain`. Bit numbers are 0 to 63 within the raw value,
numbered as the protocol's `bit_order` says (Annex A.2).

### 5.5 Enumerations

An enumeration maps integer codes to names: `{ 0: stopped, 1: running, 3:
fault }`. It may be sparse and may have negative codes. It is defined in
`enums.yaml` (`enums: { <name>: <map> }`), in a template's `enums`, or inline
in `enum`. A point with an enumeration has an INT64 tag. A raw value that is
a floating number is first rounded to the nearest integer, and must be within
0.001 of it, or the value is BAD with OUT_OF_RANGE. A code not in the table
is written UNCERTAIN with OUT_OF_RANGE. Names are for display and for state
alarms.

### 5.6 Expression grammar

Decision D-78. Virtual tags, alarm expressions, `suppress_when`, interlock
conditions, the structured text of section 9.3 and the configuration
expressions of section 2.4 use one expression grammar, based on the
expression part of the structured-text subset (reference 7.4, 7.6).

**Lexical rules.**

```
integer      = decimal_int | hex_int ;
decimal_int  = "0" | nonzero { digit } ;
hex_int      = ( "16#" | "0x" | "0X" ) hexdigit { hexdigit } ;   (IEC 61131-3 and C forms)
real         = decimal_int "." digit { digit } [ exponent ] | decimal_int exponent ;
exponent     = ( "e" | "E" ) [ "+" | "-" ] digit { digit } ;
time         = "T#" decimal_int ( "ms" | "s" | "m" | "h" | "d" ) ;
string       = "'" { any character but "'" | "''" } "'" ;   (configuration expressions only)
name_segment = ( letter | "_" ) { letter | digit | "_" } ;
name         = name_segment { "." name_segment } ;      (no space inside; a "." is part of
                                                        a name only when a segment follows)
```

- A `real` needs a digit on both sides of the point: `1.`, `.5` and `1..5`
  as a real do not exist, so `1..inputs` lexes as `1`, `..`, `inputs`.
- **Reserved words.** `AND`, `OR`, `XOR`, `NOT`, `MOD`, `DIV`, `IN` and the
  literals `TRUE`, `FALSE`, `GOOD`, `UNCERTAIN`, `BAD` are case-insensitive
  and reserved only as a whole `name` of one segment: `in`, `Mod` and
  `true` are the words, while `in.flow`, `mod.x` and `ps1.true` are names. A
  tag whose whole name is one such word is written `tag("in")`; a parameter
  or variable with such a name is refused (CF-212). Ruled by the product owner (O-14).
- **Function names are not reserved.** A `name` of one segment followed by
  `(` is a call; any other `name` is a reference. So `flow.rate`,
  `level.min`, `power.avg`, `energy.sum`, and a tag named `sum`, are
  ordinary references. A call of a name that is not in the function table
  is CF-529.
- An integer literal is at most 2^63 − 1 (`9223372036854775807`,
  `0x7FFFFFFFFFFFFFFF`); a larger one is CF-528. `-9223372036854775808` is
  the negation of a literal that is too large, so it is CF-528 too; write
  `-9223372036854775807 - 1`. A real literal that is not zero but rounds to
  zero, or that is too large to be finite (`1e-400`, `1e400`), is CF-528.
- A tag name with a segment that does not fit `name_segment` (a `-`, or a
  segment that starts with a digit) is written `tag("ps1.pump-2.flow")`.
  The argument of `tag` has the lexical form of a `pattern_string` and must
  hold no wildcard.
- Spaces and line ends separate tokens and are otherwise ignored.
- **Tokens that abut.** A number, a `time` or a string must not be followed
  directly by a letter, a digit, `_` or `#`: `3x`, `10ms` (a duration is a
  `time`, `T#10ms`) and `0x1G` are CF-520. A `name` ends at the first
  character that cannot continue it, so `a-b` is `a`, `-`, `b` (a
  subtraction) and a name holding `-` must be written with `tag("…")`.
- **Misreadings (CW-531).** Two forms read as something else than a tag of
  the same name, and stage 5 warns where that tag exists: a subtraction
  written with no space or parenthesis whose text is a tag's name
  (`ps1.pump-2` is `ps1.pump - 2` though a tag `ps1.pump-2` exists), at
  every level of a chain; and a literal word (`TRUE`, `FALSE`, `GOOD`,
  `UNCERTAIN`, `BAD`) whose text, exactly as written, is a tag's name (`true`
  when a tag `true` exists; `TRUE` beside it is not). A subtraction with a
  space (`a - 2`) is meant as one, since a tag name holds no space. The
  tree still validates; write the tag as `tag("…")`.
- **Case.** Reserved words, function names and the `T#` prefix are
  case-insensitive (`IF(`, `Sum(`, `t#5s`); the units of a `time` (`ms`,
  `s`, `m`, `h`, `d`) are lower case only (`T#5S` is CF-520); the `e` of an
  exponent may be `e` or `E`; tag, parameter and variable names are
  case-sensitive, as in section 2.1.

**Quoting in YAML.** An expression is a YAML scalar, and a plain one ends
where YAML says: a space followed by `#` starts a comment, which drops the
rest of the line, so `condition: a > 5 #x and b` is the condition `a > 5`.
Stage 3 warns (CW-530) for every scalar typed as an expression (run-time,
configuration, `for` value, or an expression where a number may stand) that
a comment ended this way; the tree still validates. Either remedy silences
it: quote the expression if the text after ` #` belongs to it, or move a
comment that is meant as one to its own line. Write an expression as
a quoted scalar when it holds ` #` or `: `, starts with `*`, `&`, `!`, `%`,
`@`, `|`, `>`, `'`, `"` or `- `, or stands in a flow collection and holds a
`,`. Double quotes need no escape for the single-quoted strings of a
configuration expression; a `"` inside them, as in `tag("…")`, is written
`\"`, or the expression is single-quoted with its `'` doubled.

**Syntax.**

```
expression   = or_expr ;
or_expr      = xor_expr { "OR" xor_expr } ;
xor_expr     = and_expr { "XOR" and_expr } ;
and_expr     = cmp_expr { "AND" cmp_expr } ;
cmp_expr     = add_expr [ cmp_op add_expr | "IN" ( range | add_expr ) ] ;
cmp_op       = "=" | "<>" | "<" | "<=" | ">" | ">=" ;
add_expr     = mul_expr { ( "+" | "-" ) mul_expr } ;
mul_expr     = unary { ( "*" | "/" | "DIV" | "MOD" ) unary } ;
unary        = [ "-" | "NOT" ] pow_expr ;
pow_expr     = primary [ "**" unary ] ;
primary      = literal | call | reference | "(" expression ")" ;
call         = name_segment "(" [ argument { "," argument } ] ")" ;
argument     = expression | pattern_string ;
reference    = name ;
range        = add_expr ".." add_expr ;                   (configuration expressions only)
for_value    = range | expression ;                       (the value of `for` in `repeat`, 4.4)
literal      = integer | real | time | string | "TRUE" | "FALSE" | "GOOD" | "UNCERTAIN" | "BAD" ;
pattern_string = '"' { any character but '"' } '"' ;      (the pattern argument of aggregates, and of `tag`)
```

- A `for` value that is not a `range` must give an INT, which stands for
  the one value it gives (`for: { n: "k" }`); any other type is CF-523.
- `.quality` and `.age` follow a `name` only; for a tag written with
  `tag("…")` the forms are `quality(tag("…"))` and `age(tag("…"))`.
- `range` appears only after `IN` and as the value of `for`, never as an
  operand: `n IN 1..5` and `n IN 1 .. 2 * k` hold a range; `1 + 2..5`,
  `x = 1..3` and a bare `1..5` are CF-520. After `IN`, a range is told from
  a value by the `..` that follows the first `add_expr` (one token of
  look-ahead).
- **Checked mechanically.** The syntax above was transcribed one to one
  into an LALR(1) parser generator, which builds its tables with no
  conflict, so the grammar is unambiguous and needs one token of
  look-ahead. The cases of conformance test 11 for syntax were run through
  it with the expected outcome, including the precedence below.

- A comparison does not chain (`a < b < c` is CF-520).
- Two departures from IEC 61131-3 structured text are deliberate: `**` is
  right-associative (`2 ** 3 ** 2` is 512), and only one unary operator is
  allowed in a row (`NOT NOT a` and `- -x` are CF-520; write `NOT (NOT a)`).
  `**` binds tighter than a unary operator: `-x ** 2` is `-(x ** 2)`, and
  `2 ** -3` is allowed.
- A `reference` is, in a run-time expression, a tag name or a tag name
  followed by `.quality` or `.age`; in a configuration expression, a
  parameter or a `repeat` variable. `x.quality` and `x.age` read the
  quality (`GOOD`, `UNCERTAIN`, `BAD`) and the age (TIME) of tag `x`
  (reference 7.4). If `x.quality` is itself a tag name, the reference is
  ambiguous and is CF-521; `quality(x)` and `age(x)` are the unambiguous
  forms.

**Types.** `BOOL`, `INT` (64-bit signed), `REAL` (binary64), `TIME`
(milliseconds, 64-bit), as reference 7.4. Configuration expressions also have
`STRING` (parameters of type `string` and `enum`, and string literals) and
`SET` (parameters of type `set`). A BOOL tag reads as BOOL, INT64 as INT,
FLOAT64 as REAL; a UINT64 tag reads as INT, and its value above 2^63 − 1
gives a BAD result with OVERFLOW. STRING tags cannot be used (CF-522), except
as the argument of `quality(x)`, `age(x)` and `is_good(x)`, which read a
tag's status and not its value (#136 c29.21, D-395).

| Operator | Operands | Result |
| --- | --- | --- |
| `+`, `-` (binary) | INT, INT | INT |
| | INT or REAL, REAL or INT | REAL |
| | TIME, TIME | TIME |
| `*` | INT, INT | INT |
| | numbers, at least one REAL | REAL |
| | TIME and INT or REAL (either order) | TIME, rounded half away from zero to whole milliseconds |
| `/` | any two numbers | REAL (true division: `250 / 1000` is 0.25) |
| | TIME, TIME | REAL |
| | TIME, INT or REAL | TIME, rounded as for `*` |
| `DIV`, `MOD` | INT, INT | INT; `DIV` truncates toward zero, `MOD` has the sign of the dividend |
| `**` | numbers | REAL |
| `-` (unary) | INT, REAL, TIME | the same type |
| `=`, `<>` | two values of one type; INT and REAL compare as REAL | BOOL |
| `<`, `<=`, `>`, `>=` | INT, REAL, TIME (numbers with numbers) | BOOL |
| `AND`, `OR`, `XOR`, `NOT` | BOOL only | BOOL |
| `IN` | STRING and SET; INT and a range | BOOL (configuration expressions) |

- BOOL never mixes with a number, and the logical operators take BOOL only:
  `NOT level < 5` on an INT tag is CF-523, not `(NOT level) < 5`. Write
  `level <> 0` or `if(b, 1, 0)`; bitwise operations on INT are functions.
- An INT overflow, a division by zero (also `DIV`, `MOD`), a `sqrt` or `ln`
  of a value out of its domain, or a REAL result that is not finite gives a
  BAD result with OVERFLOW at run time, and CF-410 in a configuration
  expression.

Functions:

| Function | Arguments | Result |
| --- | --- | --- |
| `if(c, a, b)` | BOOL, then two values of one type, or INT and REAL | The type of `a` and `b` (REAL if one is REAL). Only the chosen branch is evaluated; its quality counts with that of `c` |
| `limit(lo, x, hi)` | numbers | REAL if any is REAL, else INT |
| `min(a, b, ...)`, `max(a, b, ...)` | two or more numbers | REAL if any is REAL, else INT. Ordinary maths: every argument counts, also under `quality: ignore_bad` |
| `abs(x)` | INT, REAL, TIME | the same type |
| `sqrt`, `exp`, `ln`, `log10`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan` | number | REAL |
| `atan2(y, x)` | numbers | REAL |
| `round(x)`, `trunc(x)`, `floor(x)`, `ceil(x)` | REAL | INT (`round`: half away from zero); a value outside INT is BAD with OVERFLOW |
| `to_real(x)`, `to_int(x)` | INT, REAL | REAL; INT as `trunc` |
| `band(a, b)`, `bor(a, b)`, `bxor(a, b)`, `bnot(a)`, `shl(a, n)`, `shr(a, n)` | INT (n from 0 to 63) | INT; `shr` is logical |
| `bit(a, n)` | INT, INT | BOOL |
| `sum`, `avg`, `min_of`, `max_of`, `count_good` | one pattern string, or two or more tag references | `avg`: always REAL. `sum`, `min_of`, `max_of`: INT when every input is INT, REAL when any is REAL (a pattern that matches INT and REAL tags gives REAL). BOOL inputs are refused for these four (CF-523); `count_good` takes inputs of any type but STRING and gives INT. Aggregates: `quality: ignore_bad` leaves BAD inputs out |
| `moving_avg(x, T#5m)`, `rate(x, T#1m)`, `totalise(x, T#1h)` | a tag reference and a TIME literal | REAL. `rate` is change per second over the window; `totalise` integrates `x`, a rate per given time, into a quantity. Each call keeps its own state in the task; the window is 1 to 10,000 task cycles (CF-524). In an alarm's `expr` or `suppress_when`, which no task runs, the window is 1 s to 1 d inclusive (CF-524; D-397). A window that is not a whole number of cycles is applied as the next whole multiple of the evaluator's period, never shorter than written (D-397); an alarm's period is the alarm evaluator's |
| `quality(x)`, `age(x)`, `is_good(x)` | a tag reference, a STRING tag included | INT (`GOOD`, `UNCERTAIN`, `BAD` are the INT constants 0, 1, 2 of the tag database; compare with `=`, not `<`), TIME, BOOL |
| `tag("name")` | a `pattern_string` with no wildcard | the tag |

The transcendental functions and `**` are not correctly rounded by every C
library, so they may differ in the last bit between architectures
(section 14, test 11 allows it for them alone).

Quality and time of a result (reference 7.6): with `quality: worst` the
result has the worst quality of the inputs it used; with `quality: ignore_bad`
aggregates leave out BAD inputs, and the result is UNCERTAIN if any was left
out, BAD if all were. The source time is the newest source time among the
inputs used. A result sets no quality flag except OVERFLOW.

Patterns in aggregates are resolved at validation (section 2.5). A virtual tag
may use virtual tags; the validator orders them within each task and refuses
a cycle (CF-525), also through a pattern that matches the tag itself. A
virtual tag that uses a virtual tag of another task reads that tag's last
value, as any other input. Expressions are compiled and type-checked at
validation and run under the instruction budget of their task (section 9.1).
The derived `value_type` of a virtual tag follows from the table above:
BOOL gives `bool`, INT `int64`, REAL `float64`; TIME gives `int64`
milliseconds. It enters the tag set, so these rules are part of the format.
## 6. Logging

```yaml
# logging.yaml
aggregate_tiers:
  - { name: 1m,  interval: 1m }
  - { name: 15m, interval: 15m }
  - { name: 1h,  interval: 1h }
policies:
  process_default:
    mode: on_change
    deadband: 0.5%
    max_interval: 5m
    raw_retention: 90d
    tiers: { 1m: 1y, 1h: 10y }
  counters:
    mode: periodic
    interval: 1m
    raw_retention: 1y
    tiers: { 1h: 10y }
```

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `aggregate_tiers` | list of `{ name, interval }`, 1 to 4 | `1m` and `1h` | Reference 9.1. Intervals from `1s` to `1d`, increasing, each a whole multiple of the one before (CF-801) |
| `default_policy` | policy reference | none | Policy of tags that give no `logging`. Without it, such tags are not logged. It logs a STRING tag `on_change`, whatever its `mode`, with its other settings |
| `policies` | map of identifier to settings | none | Named settings |

Settings (reference 9.1):

| Key | Type | Meaning |
| --- | --- | --- |
| `mode` | `on_change`, `periodic`, `both` | Required |
| `deadband` | number or percentage, at least 0 | `on_change`: least change that gives a sample. Default 0 (every change) |
| `interval` | duration, `10ms` upward | `periodic`, `both`: sample period, required for them. `on_change`: the least time between two samples of the tag, a rate limit (as in the reference 12.3 example, `{ policy: process_default, interval: 1s }` on an `on_change` policy); a change within it is sampled when it ends, so the last value is never lost |
| `max_interval` | duration | `on_change`, `both`: a sample is forced after this time |
| `raw_retention` | duration | Required |
| `tiers` | map of tier name to duration | Tiers kept and their retention; a tier not listed is not kept; an unknown tier name is CF-310 |

No policy is named `none` (CF-212 at its name): `none` is the word for
"not logged" below, so a tag could not name such a policy (#136 c10.O7,
D-390).

The `logging` key of a tag or point takes one of: a policy name; `none`; a map
`{ policy, <settings> }` whose settings override the policy's one by one; or a
map of settings without `policy`, complete by itself (`mode` and
`raw_retention` required, CF-802). A STRING tag is logged `on_change` only
(CF-803). A STRING tag without `logging` takes `default_policy` with the
mode `on_change`, whatever the policy's mode, and the policy's other
settings: its `interval` is then the least time between two samples. A
STRING tag that names a `periodic` or `both` policy, or gives such a `mode`,
is CF-803.

- Quality changes are always logged (reference 9.1).
- **Retention classes** are derived after every tag's settings are resolved:
  one class per distinct pair (raw retention, tiers map), where the tiers map
  is compared as a set of (tier, retention) pairs. The class name is the
  canonical text `raw=<d>;<tier>=<d>;...`, tiers in the order of
  `aggregate_tiers`, durations in the largest unit that divides them. Sampling
  settings do not affect classes. More than 32 classes is warning CW-804
  (reference 9.2).
- An `interval` finer than the tag's refresh (its poll group period, its task
  period) is warning CW-805 (reference 9.1).
- Logging settings are not in the tag set: a change is applied live
  (reference 9.1).

## 7. Areas, outputs, interlocks and safe states

### 7.1 Areas

```yaml
# areas.yaml
areas:
  ps1:
    description: Pump station 1
    authority:
      default: web
      local_panel: { input: ps1.panel.local, active: true }
      local_blocks_auto: true
    auto_resume: false
```

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `description` | text | none | |
| `authority.default` | `cli`, `web`, `api` | `web` | Holder of authority when nothing is retained (reference 8.3) |
| `authority.local_panel` | `{ input, active }` | none | The physical local/remote switch (reference 8.3: "bound to a digital input tag"): `input` is a BOOL tag read by a driver, `active` the value that means local (`true` or `false`) |
| `authority.local_blocks_auto` | bool | `false` | Local also blocks automatic commands; needs `local_panel` (CF-718). AUTO requests do not pass `scada-cmd`, so the driver framework enforces it on the input tag itself, not on the area's authority tag (which `scada-cmd` owns): an AUTO request is accepted only while the input reads GOOD and not `active`. An input that is not GOOD blocks AUTO (fail closed; ruling R-16 of the driver interface contract). Consequence: a failed panel input also blocks automatic stops, so the area's outputs stay as they are until an operator acts in MANUAL or the input is GOOD again |
| `auto_resume` | bool | `false` | After a restart, outputs of the area resume in AUTO; with `false` they return in MANUAL and wait for an operator (reference 14.4) |

Every output, manual tag and alarm names an area. An area is used by at least
one of them, or warning CW-701. Each area gets a generated authority tag
(section 12.5).

The driver framework enforces `local_blocks_auto` (check 6 of the driver
interface contract), so each output's authority reaches the driver that
writes its target resolved, in that process's expanded file: the area, its
`local_blocks_auto` with the default applied, and its `local_panel` input
and value or none (section 13.3). A driver defaults none of it.

### 7.2 Outputs

```yaml
# outputs/ps1.yaml
interlocks:
  - name: ps1.pump2.permissive
    condition: ps1.tank.level > 0.5 AND NOT ps1.pump2.trip
    message: "tank level low or pump tripped"
outputs:
  - name: ps1.pump2.speed_cmd
    area: ps1
    kind: setpoint
    target: ps1.vfd2.speed_set
    feedback: { tag: ps1.vfd2.speed, within: 2.0, settle: 5s }
    limits: { min: 0, max: 100, rate: 10 }
    interlocks: [ps1.pump2.permissive]
    safe_state: { value: 0 }
    on_shutdown: hold
    on_control_loss: { action: safe, after: 2s }
  - name: ps1.cb1.cmd
    area: ps1
    kind: double
    target: ps1.relay1.cb_ctrl
    feedback: ps1.relay1.cb_pos
    sbo: true
    reason_required: true
    interlocks: { on: [ps1.cb1.close_permissive], off: [] }
    safe_state: hold
    on_shutdown: hold                  # explicit: a breaker keeps its position
    on_control_loss: { action: hold }
```

An output is the configured controllable point of reference 8.1. Keys:

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `name` | tag name | required | Base of the output's generated tags (section 12.5) |
| `area` | area reference | required | Reference 12.5 |
| `kind` | `single`, `double`, `pulse`, `step`, `setpoint`, `trigger`; `latch` is reserved (CF-210): it behaves as `single` | required | What a command means (table below) |
| `on_only` | bool | `true` for `trigger` and `pulse`, else `false` | Only "on" is commanded; "off" does nothing on the device (resets, group selection) and is refused |
| `target` | tag reference | required | A point with `access: rw` or `wo` (CF-702), not STRING. The tag that write requests name; its tag gets WRITABLE_BY_COMMAND (section 12.5) |
| `feedback` | tag reference, `{ on, off }` of two BOOL tags, or `{ tag, within, settle }` | required unless `no_feedback` | The state the device reports (reference 8.1): one tag, separate on and off tags, a double point, or a read-back with a tolerance and a settle time |
| `no_feedback` | `true` | | Explicit "no feedback" (reference 12.5). The write result is then the only confirmation: `<output>.status` reads ACCEPTED_UNVERIFIED, never OK, and the target's tag shows the last value written, unconfirmed |
| `feedback_timeout` | duration, `100ms` to `10m` | `10s` | Reference 8.2, step 10 |
| `sbo` | bool | `false` | Select before operate by `scada-cmd` (reference 8.2, step 6) |
| `select_timeout` | duration, `1s` to `60s` | `30s` | Reference 8.2, step 6; at most the write request lifetime of 60 s (tag database contract 14) |
| `native_select` | `at_select`, `at_operate` | `at_select` | For a target with a select on the device. Ruled by the product owner (X-1, X-7) |
| `reason_required`, `reauth` | bool | `false` | Reference 8.2, step 7; 13.2 |
| `limits` | `{ min, max, ranges, rate, release }` | none | Value validation (reference 8.2, step 4), in engineering units: `min`, `max`, or `ranges`, a list of `[lo, hi]` intervals (a union); `rate` (most change per second); `release` (below) |
| `interlocks` | list of interlock references, or `{ on: [...], off: [...] }` | required for kinds other than `setpoint` | Reference 8.2, step 5. The map form gives the interlocks per commanded direction (a close only when an earth switch is open, an open always). Ruled by the product owner (O-21) |
| `refresh` | duration, `1s` to `1d` | none | `kind: setpoint` only. The driver writes the accepted value again at this period, for devices whose setpoint lapses or that fall back when writes stop. Ruled by the product owner (X-5) |
| `auto_deadband` | number, at least 0 | 0 | For `setpoint` outputs driven by a program: `scada-control` posts a new AUTO request only when the value moved by more than this (reference 7.2, step 3 posts on change) |
| `safe_state` | per kind: `off`, `on` or `hold` for `single` and `double` (for `double`, `off` is code 1 open, `on` code 2 closed); `{ value }`, `{ raw }` or `hold` for `setpoint`; `hold` only for `step`, `pulse` and `trigger` | required (reference 12.5). A fail-safe key with `safe` and a `safe_state` of `hold` is CF-722 | The state the output is driven to when a rule says "safe". `value` is in engineering units, `raw` is the raw pattern written as it stands (section 2.3). A `step`, `pulse` or `trigger` has no safe action: its `safe_state`, `on_shutdown`, `on_control_loss` and `on_generation_change` must be `hold` (CF-719) |
| `failsafe_retry` | duration, `1s` to `60s` | `5s` | The first interval at which a fail-safe write that was not confirmed is repeated while its condition holds; it doubles after each time-out, up to 60 s (driver interface contract 8.13.4, section 7.4) |
| `failsafe_max_refusals` | 1 to 10 | 3 | After this many refusals of the fail-safe write (as the driver interface contract 8.13.4 counts them), the repeats stop, `<output>.failsafe` becomes 3 and an alarm is raised; they also stop when a write limit is spent; a new condition starts them again (8.13.3, 8.13.4) |
| `on_shutdown` | `hold`, `safe`, `release` | `safe` for a `single`, `double` or `setpoint` output on `scada-io` (reference 6.5); `hold` otherwise: remote switching outputs (below), a `step`, `pulse` or `trigger` on every protocol, and a dangerous target | Section 7.4 |
| `on_control_loss` | `{ action: hold \| safe \| release, after, latch_after, latch_window, latch_clear_after }` | `{ action: safe, after: 0s }` for a `single`, `double` or `setpoint` output on `scada-io`; `{ action: safe, after: 30s }` for a remote switching output (below); `{ action: hold }` otherwise, a `step`, `pulse` or `trigger` and a dangerous target included | Section 7.4: `scada-control` down while the output is in AUTO; `after` from `0s` to `10m`. The three `latch_*` keys are the fail-safe latch (below; D-401) |
| `on_control_loss.latch_after` | 0 to 100 | 3 when the control-loss action is `safe` or `release`; 0 when it is `hold` | The fail-safe latch (D-401): after this many control-loss actions that moved the output within `latch_window`, the output stays at its safe value and AUTO and REMOTE requests are refused until the latch is cleared. 0 turns it off. Above 0 with a `hold` action is CF-726 |
| `on_control_loss.latch_window` | duration, `1m` to `24h` | `10m` | The window in which `latch_after` actions latch the output |
| `on_control_loss.latch_clear_after` | duration, `0s` to `24h` | `30m` | The latch clears once the AUTO owner has read as UP without a break for this long; `0s` means it never clears by itself. Clearing does not move the output |
| `on_generation_change` | `hold`, `safe` | `hold` | During a coordinated restart of the data plane (reference 5.5, 19.2: "each output's behaviour during the restart" is a setting). Both values hold the output while the restart runs, and both send it safe once the restart exceeds its limit, measured by its writer (driver interface contract 8.13.1 and 8.13.2; section 13.5, G6). `safe` does not act at the start of the restart. In this version the two values behave the same; the key is kept for compatibility (D-367; follow-up #593). The one difference is interim: until a protocol driver carries out 8.13, it refuses orders to an output with `safe` (driver interface contract 8.13, R-22) |
| `task` | task reference | the task of the program that drives it, else `normal` | Owner of the AUTO request tag |
| `termination_timeout` | duration | reserved | For two-phase results of phase 9 (driver interface contract) |

**What each kind carries.** A write request carries one value (tag database
contract 9.4). The driver interface contract says what is sent for each.

| Kind | Value of the request | Written on the device |
| --- | --- | --- |
| `single` | BOOL | The target's value, through its write encoding |
| `double` | INT64: 1 off or open, 2 on or close; the target tag is INT64 with these codes, also on two coils | The `off` or `on` encoding of the target's address (Annex A.5) |
| `pulse` | BOOL `true` only | One write; the device makes the pulse. A pulse timed by the unit (an on write, then an off write after a time) is not in this version: a `duration` on a `pulse` output is CF-720, because the off write may fail and leave the output on. Such a pulse belongs in the device, or in a control program with a timer block that posts the off request again each cycle until it succeeds (ruling O-16) |
| `step` | INT64: +1 raise, −1 lower | The `on` (raise) or `off` (lower) encoding |
| `setpoint` | The target's type, in engineering units | The raw value of the inverse scaling (below) |
| `trigger` | BOOL `true` only | One write of the encoding's fixed value |

**From engineering value to raw value.** For a `setpoint`, the raw value is
computed from the requested value v. For an INT64 or UINT64 target with no
`scale`, or whose `gain` and `offset` are integers (written as integers,
section 1.2; an absent `gain` and `divide_by: 1` count as a gain of 1 and
an absent `offset` as 0; an integer target takes no other scaling, CF-517, section 4.7), it is
computed in exact integer arithmetic: the result is the exact integer
(v − offset) ÷ gain, every step checked, and it must fit the raw type, so a UINT64 target with a
negative offset is not refused for a difference above 2^63 − 1 (with no
`scale`, raw = v exactly): v −
offset must not overflow, and with `gain` it must divide by the gain
exactly; otherwise the request is refused (`INVALID_VALUE`). So values
above 2^53 are written exactly. Every other case is computed in binary64:

- with `scale: { gain, offset }`: raw = (v − offset) / gain;
- with `scale: { divide_by, offset }`: raw = (v − offset) × divide_by;
- with no `scale`: raw = v;
- then rounded half away from zero to an integer for an integer raw type
  (12.5 kW on a `divide_by: 10` register is raw 125, not 124). With a
  decimal `gain` the quotient is that of the binary64 nearest the gain, so
  a value half-way between two raw steps may round either way (12.45 on a
  gain of 0.1 need not give 125); `divide_by` is the exact form and should
  be used where a half-way value matters;
- a request value that is NaN or infinite is refused (`INVALID_VALUE`)
  before any limit is compared; a raw value that is not finite or does not
  fit the raw type is refused the same way.
- Not writable (CF-708): a point with `exponent_from`, and Modbus raw types
  `mod10k`, `epoch`, `datetime`; a `bit` or `field` point unless its
  address has a `write.mask` (Annex A.5); an `enum` point writes its code.
- `limits.release` and `safe_state` say their domain: `{ value: <v> }` is
  scaled as above, `{ raw: <pattern> }` is written as it stands. A release
  value is usually a raw pattern outside the value range (`{ raw:
  0x7FFFFFFF }`), which an engineering value could not express.
- `limits.rate` judges a request against a reference: the last value the
  writer accepted for the output, or, with none since its start, the
  target's current value if it reads good. A `wo` target is never read
  (section 4), so it has no reference before its writer has accepted a
  request. Validation therefore refuses `limits.rate` on an output whose
  target is `wo` (CF-724): the combination fails closed at configuration
  time, and the output stays commandable without it. #136 builds the
  check; it lands before any driver writes a `wo` target that has a
  `rate`.

Rules (each has its code in section 10):

- A target belongs to exactly one output (CF-703). The target's device is on
  a channel; the output's write requests go to its driver's command queues
  (section 12.3), and the driver routes them to the channel.
- `sbo` with `native_select`: whether a target has a select on the device is
  declared by its protocol at `configure` (driver interface contract), which
  `scada-conf` runs (section 13.1). With `at_select`, `select_timeout` must
  not exceed the device's select window (CF-704); with `at_operate`,
  `scada-cmd` holds the operator's selection and the driver runs the device
  select and operate together at OPERATE, which needs a device window of at
  least twice the device's `timeout` (CF-716).
- A target point that is `dangerous` makes the output dangerous: no program
  may drive it (CF-705), it cannot have `refresh`, or a `safe_state`,
  `on_shutdown`, `on_control_loss` or `on_generation_change` other than
  `hold` (CF-705), and `reason_required` and `reauth` are forced true. Its
  `on_shutdown`, `on_control_loss` and `on_generation_change` default to
  `hold` on every protocol. Its `safe_state` has no default and must be
  written, as on every output (CF-710).
- A `step`, `pulse` or `trigger` output defaults to `hold` in every
  fail-safe key, on `scada-io` too, since it has no safe action (CF-719).
  On `scada-io`, where the other kinds default to `safe`, one that leaves
  out `on_shutdown` or `on_control_loss` is CW-725; writing the key (`hold`)
  makes the hold a decision (#136 c44.T4, D-367).
- `refresh` only with `kind: setpoint`, a `volatile` target, no `sbo` and no
  `dangerous` (CF-714). A target with `storage: nvm` cannot be driven by a
  program (CF-706).
- A `trigger`, `pulse` or `on_only` output has no off value (CF-707); a
  request of `false` to it is refused (`INVALID_VALUE`), never sent as
  nothing.
- **Remote switching outputs** (ruling O-12). A `single` or `double` output
  on a protocol driver whose `safe_state` is `off` or `on` is a remote
  switching output: its `on_control_loss` defaults to `{ action: safe,
  after: 30s }` and its `on_shutdown` to `hold`. A switching output does
  the same job on remote I/O as on a local line (reference 6.5), so it does
  not stay on when control is lost. The 30 s are not 0 s, as for a local
  output, because control lost already needs the heartbeat timeout of
  `scada-control`, and a crash of `scada-control` is followed by a
  supervised restart, its attach and its first full cycle: with 0 s every
  such restart, or one scheduling stall, would trip the plant; 30 s cover
  one restart. `on_shutdown` stays `hold` so that a stop or an update of the
  driver does not stop pumps. Consequence: a driver that is stopped and not
  started again leaves such outputs as they were. With `safe_state: hold` (a
  breaker that keeps its position), a `dangerous` output (CF-705), and the
  kinds `setpoint`, `step`, `pulse` and `trigger`, both defaults stay
  `hold`. A `single`, `double` or `setpoint` output on `scada-io` keeps
  `on_shutdown: safe` and `{ action: safe, after: 0s }`. The control-loss default departs from reference 14.4,
  section 16.
- A remote switching output whose `on_control_loss` is set explicitly so
  that it holds on control loss (`hold`, or an `action` of `hold`) while its
  `safe_state` is `off` or `on` is CW-721: the safe state it names is then
  never used when control is lost. It does not fire on the defaults, nor on
  an explicit `on_shutdown: hold`, which is the default.
- Writes are one target at a time: there are no write groups (a curve or a
  table written in one request) in this version (ruling O-15).
- `release` in `on_shutdown` or `on_control_loss` needs `limits.release`
  (CF-714), and is only for a `setpoint` (CF-723).
- **The fail-safe latch** (D-401; #613). A control that restarts again and
  again would move the output at each life and send it to its control-loss
  action at each death, cycling the plant. The `latch_*` keys of
  `on_control_loss` stop that:
  - Only control-loss actions that moved the output count, one per
    condition: a repeat of the same write (driver interface contract
    8.13.4) does not count again. The writes of a reopen, of `on_shutdown`
    and of `on_generation_change` never count.
  - After `latch_after` of them within `latch_window`, the output is
    latched: it stays at its safe value, AUTO and REMOTE requests are
    refused (REJECTED `FAILSAFE_LATCHED`), and OPERATOR requests are carried
    out without clearing the latch. `<output>.failsafe` shows it (section
    12.5).
  - The latch clears when the AUTO owner has read as UP without a break for
    `latch_clear_after`, or, once phase 5's command path exists, by an
    operator's command. Clearing does not move the output.
  - The latch outlives a reload, a generation change, a restart of its
    writer and a power cut: `<output>.failsafe` is retained at once for an
    output whose control-loss action is `safe` or `release`.
  - `latch_after` above 0 with a `hold` action is CF-726: a hold moves
    nothing. 0 turns the latch off.
  - Scope: carried out for local outputs from D-401; for protocol drivers
    with phase 5's fail-safe (driver interface contract 8.13). Until then a
    protocol driver accepts the keys and does not act on them, as it does
    `on_control_loss` itself.
  - In this version the keys are validated, resolved with their defaults,
    compiled and compared at a reload, and `scada-io` does not act on them
    yet: the latch is carried out, with its persistence, by the driver
    interface contract version that adds it (D-401). A latch is never live
    without its persistence.
- An output whose target is on a channel whose protocol has no write for the
  target's address shape is CF-708.

**Status.** `<output>.status` (section 12.5) has the values of reference 8.1
and one more: 6 ACCEPTED_UNVERIFIED, for a write the device accepted whose
effect nothing confirms (`no_feedback`). A write answered TIMEOUT with no
response sets FAILED with "outcome unknown"; the feedback is still watched
until `feedback_timeout`.

**Refresh state** (ruling X-5, as changed by the product owner). The driver
refreshes the last accepted value of an output with `refresh`; the
behaviour is the driver interface contract's (refresh of setpoints). Which
value is refreshed after a newer request:

- A newer request **refused** keeps the refresh of the old, accepted value
  running. This covers a request refused before it reaches the device (by
  the driver's checks, or answered `BUSY`, `RATE_LIMITED`,
  `DEVICE_UNAVAILABLE`) and one the device rejects (an exception answer,
  REJECTED or DEVICE_ERROR).
- A newer request **executed OK** replaces the refreshed value: the
  refreshed value is always that of the last request executed OK in this
  generation. A newer request that was sent and whose outcome is unknown (a
  time-out, or a partial answer) **ends** the refresh (value 2): refreshing
  the new value would retry an operator command whose outcome is unknown,
  which reference 14.4 forbids, and refreshing the old one could undo a new
  value that did arrive.
- The refresh ends, as before, when the mode changes, its requester is lost
  (`scada-control` in AUTO, `scada-cmd` in MANUAL), the tag set changes, or
  the output's own conditions end it. Nobody re-establishes a refresh that
  ended: in MANUAL the operator writes the setpoint again.

`<output>.refresh` (section 12.5) shows it: 0 no refresh, 1 active, 2 ended
other than by a newer request executed OK, 3 active on an older value after
a refused request. 3 becomes 1 when a newer request is executed OK. Value 2
is a system alarm (phase 7), because the device then falls back after its
own time; 3 is shown on the output's faceplate.

Feedback with four states (ruling X-14): a
`double` output takes a `double_point` tag as feedback; `scada-cmd` compares
the commanded position with codes 1 and 2, treats 0 as still travelling until
`feedback_timeout`, and 3 as a failure.

### 7.3 Interlocks

An interlock (reference 8.2 step 5, 8.4) is declared once, in the
`interlocks` list of any `outputs/*.yaml` file:

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `name` | tag name | required | The interlock is also a BOOL tag of this name, true when the command is permitted |
| `condition` | expression of type BOOL | required | Section 5.6 |
| `message` | text | required | The blocking reason given to the operator (reference 8.2) |
| `task` | task reference | `normal` | The task that evaluates the tag |

- The tag is evaluated by `scada-control` like a virtual tag. A condition
  that is not GOOD blocks: the tag is written false with the input's
  quality.
- `scada-cmd` uses the tag as a permissive at steps 5 and 9 of reference 8.2.
  An output block of a program uses it as its interlock input (reference 8.4).
- Device-side preconditions (a local/remote selector on the device, a
  jumper) are interlocks on the tags that report them.
- An interlock given twice is CF-303 alone, though its tag is given twice
  too: one cause, one error. An interlock with the name of another tag is
  CF-302.

### 7.4 Safe states and fail-safe behaviour

Decision D-102. One set of keys, with one meaning in both contracts. The behaviour is the
driver interface contract's (protocol drivers) and #107's (`scada-io`);
`scada-cmd` and `scada-control` are phases 5 and 6.

| Situation | Key | Values | Delay | Default, `scada-io` output | Default, remote output |
| --- | --- | --- | --- | --- | --- |
| Orderly stop of the writer of the target (the driver or `scada-io`), an update | `on_shutdown` | `hold`, `safe`, `release` | none | `safe` (reference 6.5) for a `single`, `double` or `setpoint`; `hold` for a `step`, `pulse` or `trigger` (CW-725 where left out) and a dangerous target | `hold`, remote switching outputs included, so that a driver stop or update does not stop pumps (ruling O-12) |
| `scada-control` reads as down while the output is in AUTO | `on_control_loss` | `hold`, `safe`, `release` | `after` | `safe` at once (reference 6.5) for a `single`, `double` or `setpoint`; `hold` for a `step`, `pulse` or `trigger` (CW-725 where left out) and a dangerous target | `safe` after 30 s for a remote switching output; `hold` for the others (ruling O-12) |
| The requester of a refreshed setpoint reads as down (`scada-control` in AUTO, `scada-cmd` in MANUAL) | none | refreshing stops; in AUTO `on_control_loss` then applies; in MANUAL the device's own fallback acts | | | |
| `scada-cmd` reads as down while the output is in MANUAL | none | hold: an operator-held output does not drop at a restart of `scada-cmd` | | hold | hold |
| Coordinated restart of the data plane (a generation change) | `on_generation_change` | `hold`, `safe`: both hold while the restart runs and go safe once it exceeds its limit, measured by the writer itself (reference 5.5, 19.2; section 13.5, G6; driver interface contract 8.13.2) | `data_plane.generation_change_limit` | `hold` | `hold` |
| The unit or its link to the device fails | none on the unit | the device's own communication-loss behaviour, set on the device (reference 14.4) | | | |
| After a restart | `areas.<area>.auto_resume` | outputs are not driven until a full control cycle with valid inputs and the restore of retained modes and setpoints; AUTO resumes per area | | A GPIO output must be given a level when it is requested: its `at_start` key (Annex B) | |

The behaviour of each row is the driver interface contract's (protocol drivers,
`scada-io`); its table cites these keys and defaults.

- `safe` drives the target to its `safe_state`; `release` writes
  `limits.release`; `hold` leaves the device as it is and, for a refreshed
  setpoint, stops refreshing.
- **When a fail-safe action is taken, repeated and ended** is defined once,
  as a state machine per output and per key, in the driver interface
  contract: 8.13.1 the cases and defaults, 8.13.2 control lost and the other
  conditions, 8.13.3 the states of an output and `<output>.failsafe`,
  8.13.4 fail-safe writes and their repeats, 8.13.5 the audit record. This
  contract defines only the keys and cites it. That state machine says what starts and ends each condition
  (control lost as defined there, ruling R-18; shutdown; a generation
  change), the grace at boot and after a generation change (so that the
  local default `{ action: safe, after: 0s }` does not defeat `at_start:
  hold` or `on_generation_change: hold`), that a change to MANUAL or any
  accepted request for the output ends the condition and cancels a pending
  repeat at once, how a write that was not confirmed is repeated (starting
  at `failsafe_retry`, with back-off, within `write_limits` and the budget
  of an `nvm` target, and stopping after a stated number of refusals), who
  owns `<output>.failsafe` and when it returns to 0, and which checks of a
  write request a fail-safe write passes. **Review by a person.** Repeating
  a fail-safe write is an exception to "a write is never retried", for
  fail-safe actions only (ruling R-11 of
  the driver interface contract).
- **A fail-safe write never waits for an audit record.** "No audit, no
  action" (reference 5.3, 8.2 step 8) is a rule for commands. A safe state on
  a failure is the configured answer to that failure, and the audit service
  may be down in the same failure. The write is made, then journalled
  best-effort: the record is posted, and a refused post is counted and
  logged. Ruled by the product owner (O-1), because it qualifies
  "no audit, no action" for fail-safe actions only.
- A crash of `scada-io` itself leaves its local outputs as the hardware
  leaves them; the mechanism that drives safe states after a crash is in
  Annex B.4.

The behaviour itself is built in phases 2 (`scada-io`, #107) and 5; phase 2
validates the keys.
## 8. Alarms

An alarm (reference 10.1) is given in the `alarms` list of a point, a bit or a
tag, or in `alarms/*.yaml` with the tag it watches.

```yaml
# alarms/ps1.yaml
priorities: [critical, high, medium, low]
max_shelve: { critical: 1h, high: 8h, medium: 24h, low: 7d }
classes: [process, equipment, system]
alarms:
  - { id: level_hh, tag: ps1.tank.level, type: high_high, limit: 4.8, deadband: 0.1,
      priority: critical, area: ps1, message: "tank level very high", guidance: "stop pumps P1 and P2" }
  - id: dry_run
    name: ps1.pump2.dry_run
    type: expression
    expr: ps1.pump2.running AND ps1.pump2.flow < 1.0
    on_delay: 30s
    priority: high
    area: ps1
    suppress_when: ps1.station.maintenance
```

Keys of the file:

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `priorities` | list of identifiers, 1 to 8, most urgent first | `[critical, high, medium, low]` | Reference 10.1. At most one file of the tree may give it (CF-811) |
| `max_shelve` | map of priority to duration | `8h` for every priority | Reference 10.2. Same rule |
| `classes` | list of identifiers | `[process, system]` | Same rule |
| `alarms` | list | none | |

Keys of an alarm:

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `id` | identifier | the `type` | Unique per tag (CF-812) |
| `tag` | tag reference | the point or tag it is written in | Required in `alarms/*.yaml` except for `type: expression` |
| `name` | tag name | none | Required for `type: expression`: the base name of its state tags |
| `type` | `high_high`, `high`, `low`, `low_low`, `deviation`, `rate_of_change`, `state`, `bad_quality`, `expression` | required | Reference 10.1 |
| `limit` | number, or tag reference | required for the four limit types, `deviation`, `rate_of_change` | A tag reference makes the limit adjustable (reference 10.1) |
| `deadband` | number or percentage, at least 0 | 0 | Hysteresis on return to normal |
| `setpoint` | tag reference | required for `deviation` | Alarm when the absolute difference exceeds `limit` |
| `per` | duration | `1s` for `rate_of_change` | Rate is change per this time |
| `alarm_on` | value or list | required for `state` | Values, or enumeration names, that are the alarm state |
| `expr` | BOOL expression | required for `expression` | Section 5.6 |
| `on_delay`, `off_delay` | duration, `0s` to `1d` | `0s` | |
| `priority` | priority name | required | |
| `area` | area reference | the tag's area, else required | |
| `class` | class name | first class | |
| `latched` | bool | `false` | |
| `suppress_when` | BOOL expression | none | Suppressed by design while true |
| `message` | text | the tag name and type | What happened |
| `guidance` | text | none | What to do |

- Limits are checked against the type: `high_high` above `high`, `low` above
  `low_low`, where both are numbers (CF-813). An alarm on a STRING tag is
  CF-814. On a BOOL tag, an alarm of one of the six types that take a
  `limit` (the four limit types, `deviation`, `rate_of_change`) is CF-815;
  `state` and `bad_quality` are allowed.
- Every alarm gets generated state tags owned by `scada-alarm` (section 12.5).
  They are retained, so acknowledgement and shelving survive a restart
  (reference 10.2), and refuse `retain_max_age` (section 5.2).
- Alarm limits and texts are not in the tag set: a change is applied live.
  Adding or removing an alarm adds or removes its state tags, which changes
  the tag set.
- Notification rules are phase 7 (`notifications.yaml`, reserved).

## 9. Control

### 9.1 Tasks

```yaml
# control/tasks.yaml
tasks:
  fast:   { period: 10ms,  priority: 90, rt_required: false, programs: [] }
  normal: { period: 100ms, priority: 50, programs: [ps1_level, ps1_seq] }
  slow:   { period: 1s,    priority: 20, programs: [reports] }
```

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `tasks.<name>.period` | duration, `10ms` to `1h` | required | Reference 7.1 |
| `tasks.<name>.priority` | 1 to 90 | 50 | Thread priority; in the real-time tier, the `SCHED_FIFO` priority. It is below `realtime.io_priority` of `system.yaml` (CF-906), and never 99, the level of the kernel's own per-CPU threads |
| `tasks.<name>.scan_group` | reserved | | Run once per scan of a synchronous scan group instead of on a timer (reference 6.2, 7.1). Reserved in both contracts until real-time protocol drivers are added by a later minor version (ruling O-4) |
| `tasks.<name>.rt_required` | bool | `false` | Reference 4.3, 7.5 |
| `tasks.<name>.overrun_alarm_after` | 1 to 1,000 | 3 | Consecutive overruns that raise a system alarm (reference 7.2) |
| `tasks.<name>.budget` | 1,000 to 100,000,000 | 1,000,000 | Instruction budget per cycle, for each program and the virtual tags of the task (reference 7.4) |
| `tasks.<name>.programs` | list of program references | `[]` | The ordered list of programs (reference 7.1) |

- Without `control/tasks.yaml`, the tasks `fast` (10 ms), `normal` (100 ms)
  and `slow` (1 s) exist (reference 7.1). A file replaces them all. What
  falls to the default task `normal` (a virtual tag or an interlock
  without `task`, an internal tag without `task` that no program writes,
  an output without `task` that no program drives) needs a `normal` in
  that file: without it, each is CF-310 at its name (stage 5).
- The shortest period of the tree's tasks, capped at 100 ms, is
  `scada-io`'s scan period, and 10 ms when the tree has no task (a
  `tasks.yaml` whose `tasks` is empty). Validation writes it into `io`'s
  expanded file (13.3, D-317).
- Every program is listed in exactly one task (CF-901). A program file that
  gives `task` must name that task (CF-902).
- Timing rules of reference 7.5: a task whose period is shorter than the poll
  period of any input it reads is warning CW-903; a task marked
  `rt_required` that reads a tag of anything but `scada-io` is CF-904
  (synchronous scan groups are reserved). The CPUs of real-time threads
  are `realtime.cpus` in `system.yaml`.

### 9.2 Function block programs

```yaml
# control/ps1_level.yaml
program: ps1_level
task: normal
blocks:
  - id: level_pid
    type: pid
    in:  { pv: ps1.tank.level, sp: ps1.tank.level_sp }
    params: { kp: 2.0, ti: 60s, td: 0s, out_min: 0, out_max: 100 }
    tunable: [kp, ti]
    on_bad_input: { action: hold, then_safe_after: 30s, safe_value: 0 }
  - id: speed_out
    type: analog_output
    in:  { value: level_pid.out, interlock: ps1.pump2.permissive }
    output: ps1.pump2.speed_cmd
```

| Key | Type | Meaning |
| --- | --- | --- |
| `program` | identifier | Equals the file name |
| `task` | task reference | Optional; must agree with `tasks.yaml` |
| `blocks` | list | Executed in data-flow order; where two orders are possible, in list order |
| `blocks[].id` | identifier | Unique in the program |
| `blocks[].type` | block type | A type registered in the block library (reference 7.3); unknown is CF-910 |
| `blocks[].in` | map of input pin to source | A source is a tag reference, `<block id>.<pin>`, a literal, or `{ tag, max_age }` / `{ from, prev: true }` |
| `blocks[].params` | map | Parameters of the block type, checked against its declaration (CF-911) |
| `blocks[].tunable` | list of parameter names | Parameters exposed as retained tags (reference 7.3, section 12.5) |
| `blocks[].on_bad_input` | `{ action: hold \| safe_value \| propagate, then_safe_after, safe_value }` | Reference 7.3; default from the block type (regulation and output blocks: `hold`) |
| `blocks[].out` | map of output pin to tag reference | Writes the pin to an internal tag of this task (CF-905) |
| `blocks[].output` | output reference | For output blocks: the output whose AUTO request the block writes |

- A source `a.b` is a block pin if `a` is a block id of the program, else a
  tag; if both exist the reference is CF-912.
- Every input pin a block type declares required is connected (CF-913); pin
  types match (BOOL, INT, REAL, TIME), with INT widened to REAL (CF-914).
- The block graph has no cycle (CF-915) except through a source marked
  `prev: true`, which reads the value of the previous cycle (reference 12.5,
  "unintended loops").
- An output is driven by at most one block of one program (CF-916), and only
  from the task that owns its AUTO request: an output whose `task` names
  another task than the program's is CF-917, at that `task`.
- The block catalogue (types, pins, parameters, defaults) is the block
  library's declaration, built in phase 6; the validator reads it from the
  library. Phase 2 validates the structure above and the block types the
  library declares at that time.

### 9.3 Structured-text programs

**Not available in this version.** Every file `control/<name>.st` is
refused with CF-920 at line 1, column 1, message `structured text is not
available in this version`, in stage 2, after the limits of stage 1. A tree
with a `.st` file is therefore not committed: a program that is not run must
not look accepted. The grammar below is the one a later version implements
(phase 6); until then CF-920 means "not available", and CF-921 and CF-922 do
not arise.

A file `control/<name>.st` holds one program:

```
PROGRAM ps1_seq
VAR
  start_delay : TON;
  step : INT := 0;
END_VAR
start_delay(IN := ps1.start_request AND ps1.pump2.permissive, PT := T#5s);
IF start_delay.Q AND step = 0 THEN
  ps1.pump2.speed_cmd := 60.0;
  step := 1;
ELSIF NOT ps1.start_request THEN
  ps1.pump2.speed_cmd := 0.0;
  step := 0;
END_IF;
END_PROGRAM
```

```
program     = "PROGRAM" identifier { var_block } { statement } "END_PROGRAM" ;
var_block   = "VAR" { var_decl } "END_VAR" ;
var_decl    = identifier ":" ( type | block_type ) [ ":=" literal ] ";" ;
type        = "BOOL" | "INT" | "REAL" | "TIME" ;
statement   = ( assignment | if_stmt | case_stmt | for_stmt | fb_call ) ";" ;
assignment  = target ":=" expression ;
target      = identifier | tag_ref ;
if_stmt     = "IF" expression "THEN" { statement }
              { "ELSIF" expression "THEN" { statement } }
              [ "ELSE" { statement } ] "END_IF" ;
case_stmt   = "CASE" expression "OF" { case_label { "," case_label } ":" { statement } }
              [ "ELSE" { statement } ] "END_CASE" ;
case_label  = integer | integer ".." integer ;
for_stmt    = "FOR" identifier ":=" integer "TO" integer [ "BY" integer ] "DO"
              { statement } "END_FOR" ;
fb_call     = identifier "(" [ identifier ":=" expression { "," identifier ":=" expression } ] ")" ;
```

`expression`, `literal` and `identifier` are those of section 5.6, and `tag_ref` is its `reference` naming a tag;
a block instance's outputs are read as `inst.Q` in expressions. Comments are
`(* ... *)` and `// ...` to the end of the line.

- No `WHILE`, `REPEAT`, pointers, dynamic memory, recursion or user types
  (reference 7.4). `FOR` bounds are integer literals, at most 10,000
  iterations (CF-921).
- A program may assign to an internal tag of its task, to a local variable,
  or to an output (its AUTO request). Anything else is CF-922.
- Local variables are not retained; a value that must survive a restart is an
  internal tag with `retain: true`.
- Programs are compiled to bytecode at validation; a syntax or type error
  blocks the commit with its file and line (CF-920, reference 7.4).

## 10. Validation rules and error codes

Each rule has a stable code and a fixed message. Placeholders in braces are
filled from the tree. Codes `CF-` are errors, which block a commit; codes
`CW-` are warnings. Decision D-77: the codes, their numbering by section, and
the rule that a code never changes meaning once 1.0 is cut.

The list covers reference 12.5 and the survey's rules. A new rule gets a new
code; a rule that is removed keeps its code unused. These are the codes of
every configuration refusal, also of those that need a protocol's
knowledge: `scada-conf` runs each protocol's `configure` (section 13.1),
whose refusals carry codes CF-650 to CF-699, listed in the protocol's annex,
and the shared driver framework's own refusals and warnings on the same run
carry CF-641 to CF-649 and CW-641 to CW-649 (10.6). The framework also gives
CW-606, CW-608 and CW-609 on that run, because all three need the block
plans.
The driver interface contract cites these codes; its own codes are for
runtime diagnostics only.

### 10.1 Files and syntax (CF-1xx)

| Code | Rule | Message |
| --- | --- | --- |
| CF-101 | A file at a path section 1 does not list, a reserved file, a file that is not a regular file or directory, or a path outside the path grammar; also, only when `scadactl config stage` reads a tree (13.2), a regular file with more than one link | `{path} is not a file of the configuration tree`; for the second, `{path} has more than one link` |
| CF-102 | A file name does not match its name key | `{path}: the file name must be {expected}.yaml` |
| CF-103 | `system.yaml` missing | `system.yaml is missing` |
| CF-110 | Outside the YAML subset | `{construct} is not allowed in configuration files` |
| CF-111 | Duplicate key | `duplicate key {key}` |
| CF-112 | Null or empty value | `{key} has no value` |
| CF-113 | A size limit exceeded | `{what} exceeds its limit of {limit}` |
| CF-114 | Not valid UTF-8, or a control character | `invalid character at byte {offset}` |

### 10.2 Schema (CF-2xx)

| Code | Rule | Message |
| --- | --- | --- |
| CF-201 | Unknown key | `unknown key {key} in {object}` |
| CF-202 | Missing required key | `{object} needs {key}` |
| CF-203 | Wrong type, or a scalar that matches no form of its type (section 1.2) | `{key} must be {type}` |
| CF-204 | Value out of range | `{key} must be between {min} and {max}` |
| CF-205 | Not one of the allowed values | `{key} must be one of {values}` |
| CF-206 | Bad duration, size or percentage | `{value} is not a valid {kind}` |
| CF-207 | Keys that exclude each other | `{key} cannot be given with {other}` |
| CF-208 | A key that needs another | `{key} needs {other}` |
| CF-210 | A reserved key or value | `{key} is reserved and not available in this version` |
| CF-211 | `format` not supported | `format {n} is not supported; this version reads format {m}` |
| CF-212 | A name that breaks its grammar or length (section 2.1) | `{name} is not a valid {kind} name` |
| CF-213 | A plain value where a secret is required | `{key} must be a secret reference` |
| CF-214 | A secret reference (phase 2) | `secrets are not available in this version` |

### 10.3 Names and references (CF-3xx)

| Code | Rule | Message |
| --- | --- | --- |
| CF-301 | A user tag name in `sys` | `tag names starting with sys. are reserved` |
| CF-302 | A tag name used twice; not an interlock given twice, which is CF-303 alone (section 7.3) | `tag {name} is defined twice; first at {file}:{line}` |
| CF-303 | A device, channel, template, policy, area, program, task, enumeration or interlock name used twice | `{kind} {name} is defined twice; first at {file}:{line}` |
| CF-310 | A reference that does not resolve | `{kind} {name} does not exist` |
| CF-311 | A pattern that matches nothing: a tag pattern of an expression, or a point pattern of `applies_to` (4.9) | `pattern {pattern} matches no {tag\|point}`: `tag` for an expression's pattern, `point` for `applies_to`'s (#136 c25.8, D-391) |
| CF-312 | A reference to a tag of the wrong type | `{name} must be a {type} tag` |

### 10.4 Templates and instances (CF-4xx)

| Code | Rule | Message |
| --- | --- | --- |
| CF-401 | `extends` cycle, or deeper than 4 | `template {name}: extends {problem}` |
| CF-402 | A tag name longer than 127 bytes after the prefix (#119) | `tag name {name} is {n} bytes, the limit is 127` |
| CF-403 | A generated tag name longer than 127 bytes | `generated tag {name} is {n} bytes, the limit is 127` |
| CF-410 | A configuration expression that fails | `expression {expr}: {reason}` |
| CF-411 | A parameter without value | `parameter {name} needs a value` |
| CF-412 | A parameter value of the wrong type or range | `parameter {name}: {reason}` |
| CF-413 | `disable`, `only` or `overrides` of an unknown point | `point {name} does not exist in template {template}` |
| CF-414 | More than 65,536 points after expansion | `template {name} expands to {n} points, the limit is 65536` |
| CF-415 | A child changes a parameter's type | `parameter {name} cannot change its type` |
| CF-416 | Two points of one name in one level, or an instance point that exists | `point {name} is defined twice` |
| CF-417 | A point without `address` in a protocol template after expansion | `point {name} has no address` |
| CF-419 | `when` in `defaults` or `overrides` | `when cannot be given in {key}` |
| CF-420 | `protocol` of the template does not match the channel's | `template {name} is for {protocol}, the channel is {channel_protocol}` |
| CF-421 | Base and protocol template mixed wrongly | `template {name}: {reason}` |
| CF-422 | A point merged from two `repeat` blocks that bind one variable to two values (section 4.5, step 3.2) | `point {name}: variable {var} is {a} in {template_a} and {b} in {template_b}` |

### 10.5 Tags and expressions (CF-5xx)

| Code | Rule | Message |
| --- | --- | --- |
| CF-504 | A `value_type` that cannot hold the raw value; a `value_type` other than `int64` on an enumeration or a double point (4.7; D-393) | `{name}: value_type {type} cannot hold {raw_type}`; for a code, `{name}: value_type {type} cannot hold an enumeration; use int64` or `… cannot hold a double point; use int64` |
| CF-505 | A percentage without `range` | `{name}: a percentage needs range` |
| CF-506 | `retain_now` or `retain_max_age` without `retain` | `{key} needs retain: true` |
| CF-507 | A STRING tag with `retain: true` | `string tags cannot be retained` |
| CF-508 | `retain_max_age` on a mode, authority, alarm state or counter tag (#89) | `retain_max_age is not allowed on {kind} tags` |
| CF-509 | `retain_now` on a point tag or virtual tag | `retain_now is allowed on internal and manual tags only` |
| CW-510 | `retain_max_age` before the service that owns the tag passes its bounds at attach (#101) | `retain_max_age has no effect until the service that owns the tag supports it` |
| CW-511 | `retain_max_age` on a unit whose `time.sync.mode` is `none` (section 5.2; #136 c58.3, D-378) | `retain_max_age restores the value BAD after every reboot or power cut: time.sync.mode is none` |
| CF-520 | Expression syntax | `expression: {reason} at column {col}` |
| CF-521 | An ambiguous `.quality` or `.age` | `{ref} is both a tag and an attribute; use quality() or age()` |
| CF-522 | A STRING tag in an expression, except as the argument of `quality()`, `age()` or `is_good()` (5.6; D-395) | `string tag {name} cannot be used in an expression; use quality({tag}), age({tag}) or is_good({tag})`, `{tag}` the name unquoted |
| CF-523 | A type mismatch | `expression: {reason}` |
| CF-524 | A time function window out of range: in a task, 1 to 10,000 of its cycles; in an alarm, 1 s to 1 d (D-397) | `{function}: the window must be 1 to 10000 cycles of task {task}`; in an alarm, `{function}: the window of an alarm must be 1s to 1d` |
| CF-525 | A cycle of virtual tags | `virtual tags form a cycle: {names}` |
| CF-526 | An expression too long or too deep | `expression exceeds {limit}` |
| CF-527 | A virtual tag whose result type does not match `value_type` | `{name}: the expression gives {type}` |
| CF-528 | An integer literal above 2^63 − 1, or a real literal that underflows to zero or overflows (section 5.6) | `literal {text} is out of range` |
| CF-529 | A call of a name that is not a function (section 5.6) | `{name} is not a function` |
| CW-530 | A plain scalar typed as an expression that a comment (` #`) ended, at stage 3 (section 5.6, "Quoting in YAML") | `a comment ends this plain expression; quote the expression if " #…" belongs to it, or move the comment to its own line` |
| CW-531 | A subtraction written with no space, or a literal word, whose text is the name of an existing tag, at stage 5 (section 5.6, "Misreadings") | `{text} is read as {a subtraction \| the literal WORD}, but tag {text} exists; write tag("{text}")` |
| CF-516 | An integer scaling that cannot fit the value type for the raw type's whole range | `{name}: raw x gain + offset can exceed {type}` |
| CF-517 | A `value_type` of `int64` or `uint64` with a scaling that is not integer: `divide_by` above 1, a `gain` or `offset` written as a decimal, or `exponent_from` (section 4.7) | `{name}: value_type {type} needs an integer scaling; use float64` |

### 10.6 Drivers, devices and points (CF-6xx)

| Code | Rule | Message |
| --- | --- | --- |
| CF-601 | Two devices on one channel with the same address, or overlapping ranges, where the protocol forbids it (reference 12.5; Annex A.3) | `devices {a} and {b} overlap at {address}` |
| CF-602 | Two points of one device that overlap where the protocol forbids it | `points {a} and {b} overlap at {address}` |
| CF-603 | An address not valid for the protocol; among them a `field` on a raw type that is not an integer, or past its width (A.2; D-394) | `{name}: {reason}`; for a field, `field [{lo}, {hi}] is wider than {raw_type}` or `a field takes an integer raw type, not {raw_type}` |
| CF-604 | An unknown poll group | `poll group {name} does not exist on channel {channel}` |
| CF-605 | More devices on a channel than `limits.max_devices_per_channel` | `channel {name} has {n} devices, the limit is {limit}` |
| CW-606 | Pacing cannot serve a poll group. Ruled by the product owner (X-13): a warning. Given by a protocol's check mode at stage 7 (13.1), from the block plans: the larger of the group's requests of one period times the channel's `min_request_interval`, and each unit's times its interval; a lower bound. Groups are served by priority (driver interface contract 6.2), so a lower-priority group on the same channel may be starved too | `channel {name}: poll group {group} needs about {needed} per cycle at the configured pacing, its period is {period}` |
| CW-607 | The slowest poll period or `backoff_max` is longer than the device's `idle_timeout` and `keepalive` is off | `device {name}: the connection may be closed between polls; set keepalive` |
| CW-608 | The requests of a poll group, with their line time at the channel's baud rate (section 4.11), do not fit its period. Serial lines only; given by a protocol's check mode at stage 7 (13.1): each request's frame, its longest answer's and the 3.5-character silences, at the channel's character format. The pacing is not counted here; it is CW-606's | `channel {name}: poll group {group} needs {needed} on the line, its period is {period}` |
| CW-609 | A device of a protocol driver that no request can probe without reading a `side_effect` or `exclusive` range (driver interface contract 7.4; #136 c8.1, D-366): it has no probe request, no identity cycle, and a poll request that reads such a range, or it reads nothing. Given by a protocol's check mode at stage 7 (13.1), from the block plans, at the device; not for a disabled device. Once demoted or refusing, such a device is not probed: a reconnect after a lost connection or a restart polls it again; on a serial line, or on a connection that other devices keep alive, only a restart polls it again. Add a readable point outside every range, or an identity check, to have it probed | `device {name}: no request can probe it without reading a side_effect or exclusive range; once demoted it is polled again only after a reconnect or a restart (a reload that changes it, or of the process)` |
| CW-642 | An output's list of writes holds its unit longer than the unit's shortest poll period, or than the shortest `idle_timeout` or `keepalive` of the unit's enabled devices: a list of n writes keeps the write interval between its writes, so the unit and its siblings are neither polled nor kept alive for (n − 1) intervals (driver interface contract 6.6, 17.1; #136 C-10, D-385). Given by the shared driver framework's compile, so by a protocol's check mode at stage 7 (13.1), once a unit, at the output with the unit's longest list. A warning only. Shorten the list, lower `min_write_interval`, or lengthen the poll period or the time-outs | `output {name}: its write list holds unit {id} for {held}, longer than {limit} {duration}` (`its shortest poll period`, `idle_timeout` or `keepalive`; `device {name}` for a device that is a unit of its own) |
| CF-610 | Points decoded from one side-effect range in different poll groups; a side-effect range used by an identity check or a write; a `no_read` range read by a point or an identity check; a side-effect or `exclusive` range that overlaps another range kind | `range {range} of device {device}: {reason}` |
| CF-611 | `max_age` below `update_period` | `point {name}: max_age is shorter than the device's update period` |
| CF-612 | A companion (exponent, quality, time, health) in another poll group than the point that uses it, or not read by the same device | `point {name}: {companion} must be in poll group {group}` |
| CF-613 | A double point without a needed `states` map | `point {name}: states must be given` |
| CF-614 | A `wo` point in a poll group or with alarms or logging | `point {name} is write-only and cannot be read` |
| CF-615 | A device function not in the device's supported set (Annex A) | `point {name} needs function {fn}, which device {device} does not support` |
| CF-616 | An identity check on a point that is not read | `identity check {n} of {device}: point {point} is not read` |
| CF-617 | More than 16 health rules apply to one point (section 4.9) | `point {name}: more than 16 health rules apply to it` |
| CF-618 | A bit, a field or `bits` in a template without `bit_order` | `template {name} uses bits and needs bit_order` |
| CF-619 | A writable point without `storage` | `point {name} is writable and needs storage: volatile or nvm` |
| CF-620 | Two channels on one serial device path | `channels {a} and {b} use {device}` |
| CW-621 | Two channels to one host and port | `channels {a} and {b} both connect to {endpoint}; most devices allow one client` |
| CF-622 | A key or value of a protocol schema refused by its rules (Annex A.1: `data_bits` 7 on RTU, a loopback, multicast or broadcast address) | `{key}: {reason}` |
| CF-623 | A writable (`rw`, `wo`) point of a local (`io`) channel with `write_limits`, or with `storage: nvm`, which gives it default write limits (Annex B.2; D-275) | `point {name} is local I/O and cannot have write_limits` or `... cannot have storage: nvm, which gives it write_limits` |
| CF-640 | `keep_last` (in `on_invalid` or an `action`) on a point without `max_age` | `point {name}: keep_last needs max_age` |
| CF-641 to CF-649, CW-641 to CW-649 | Reserved for refusals and warnings of the shared driver framework when it compiles a process's expanded file (driver interface contract), each listed there. They are a second line: validation refuses the same trees first wherever it can, so a committed version never meets them unless validation and the framework disagree | as listed |
| CF-650 to CF-699 | Refusals of a protocol's `configure` and `plan` (section 13.1), each listed in the protocol's annex | as listed |

### 10.7 Areas and outputs (CF-7xx)

| Code | Rule | Message |
| --- | --- | --- |
| CW-701 | An area used by nothing | `area {name} is not used` |
| CF-702 | An output target that is not a writable point | `output {name}: target {tag} is not a writable point` |
| CF-703 | A target in two outputs | `tag {tag} is the target of outputs {a} and {b}` |
| CF-704 | `select_timeout` longer than the device's select window | `output {name}: select_timeout {t} exceeds the device's select window {w}` |
| CF-705 | A dangerous output driven by a program, or with `refresh`, a `safe_state`, `on_shutdown` or `on_control_loss` other than `hold` | `output {name} is dangerous: {reason}` |
| CF-706 | An `nvm` target driven by a program, or with `refresh` | `output {name} writes non-volatile memory and cannot be written cyclically` |
| CF-707 | An off value for an `on_only` output | `output {name} is on-only` |
| CF-708 | A target address the protocol cannot write | `output {name}: the protocol cannot write {address}` |
| CF-709 | No `feedback` and no `no_feedback` | `output {name} needs feedback or no_feedback: true` |
| CF-710 | No `safe_state` | `output {name} needs a safe_state` |
| CF-711 | A switching output without `interlocks`. Ruled by the product owner (O-21) | `output {name} needs interlocks (an empty list if none applies)` |
| CW-712 | Retired in 0.32 (D-365) and kept reserved: no longer given. An empty interlock list, or a map with both lists empty, is accepted without a diagnostic; only a missing `interlocks` is refused (CF-711) | — |
| CF-713 | A value (limit, safe value, release) outside the target's type | `output {name}: {key} does not fit the target's type` |
| CF-714 | `refresh` on a kind other than `setpoint`, on an `nvm` target, with `sbo`; `release` in `on_shutdown` or `on_control_loss` without `limits.release` | `output {name}: {reason}` |
| CF-715 | A feedback tag of the wrong kind for the output's kind | `output {name}: feedback must be {kind}` |
| CF-716 | `native_select: at_operate` with a device select window below twice the device's `timeout` | `output {name}: the device's select window {w} is too short for at_operate` |
| CF-717 | An output with `refresh` whose program's output block also refreshes it (reference 7.2, step 3) | `output {name} is refreshed twice` |
| CF-718 | `local_blocks_auto` without `local_panel`, or a `local_panel.input` that is not a BOOL tag read by a driver | `area {name}: {reason}` |
| CF-719 | A `step`, `pulse` or `trigger` output whose `safe_state` or fail-safe key is not `hold` | `output {name}: a {kind} output has no safe action; use hold` |
| CF-720 | A `duration` on a `pulse` output (a pulse timed by the unit) | `output {name}: the device must time the pulse` |
| CF-723 | `release` in a fail-safe key of an output that is not a `setpoint` (a release value has a meaning only for a setpoint, driver interface contract 8.3) | `output {name}: release is only for setpoints` |
| CF-722 | `safe` in `on_shutdown`, `on_control_loss` or `on_generation_change` while `safe_state` is `hold` | `output {name}: action safe needs a safe_state other than hold` |
| CF-724 | `limits.rate` on an output whose target is `wo` (section 7.2). #136 | `output {name}: limits.rate needs a reference value, and none exists for a write-only target` |
| CF-726 | `on_control_loss.latch_after` above 0 on an output whose control-loss action is `hold` (section 7.2; D-401): a hold moves nothing, so there is nothing to count | `output {name}: latch_after needs an on_control_loss action other than hold` |
| CW-725 | A `step`, `pulse` or `trigger` output on `scada-io`, not `dangerous`, without `on_shutdown` or without `on_control_loss`'s `action` (section 7.2; #136 c44.T4, D-367) | `output {name}: a {kind} on scada-io holds on shutdown and on control loss; write {keys} to say so`, where `{keys}` names what is missing: `on_shutdown`, `on_control_loss.action`, or both |
| CW-721 | A `single` or `double` output on a protocol driver, not `dangerous`, with `safe_state` `off` or `on`, whose `on_control_loss` is set explicitly so that it holds on control loss (section 7.2, ruling O-12) | `output {name} holds on control loss although its safe_state is {state}` |

### 10.8 Alarms and logging (CF-8xx)

| Code | Rule | Message |
| --- | --- | --- |
| CF-801 | Tier intervals not increasing or not multiples | `aggregate tier {name}: {reason}` |
| CF-802 | Inline logging settings without `mode` or `raw_retention` | `logging of {name} needs {key}` |
| CF-803 | A STRING tag whose `logging` gives a mode other than `on_change` | `string tag {name} can be logged on change only` |
| CW-804 | More than 32 retention classes | `{n} retention classes; more than 32 increases the number of open files` |
| CW-805 | A logging interval finer than the tag's refresh | `{name}: interval {i} is finer than the tag's refresh {r}` |
| CF-811 | `priorities`, `max_shelve` or `classes` in two files | `{key} is given in {a} and {b}` |
| CF-812 | Two alarms of one id on one tag | `tag {name} has two alarms with id {id}` |
| CF-813 | Limits in the wrong order | `tag {name}: {a} must be above {b}` |
| CF-814 | An alarm on a STRING tag | `string tag {name} cannot have alarms` |
| CF-815 | A limit, `deviation` or `rate_of_change` alarm on a BOOL tag | `BOOL tag {name} cannot have a {type} alarm` |

### 10.9 Control (CF-9xx)

| Code | Rule | Message |
| --- | --- | --- |
| CF-901 | A program in no task or in two | `program {name} must be in exactly one task` |
| CF-902 | A program's `task` disagrees with `tasks.yaml` | `program {name}: task {a} disagrees with tasks.yaml ({b})` |
| CW-903 | A task faster than the poll period of an input (reference 7.5) | `task {task} runs every {p} but reads {tag}, polled every {q}` |
| CF-904 | An `rt_required` task with an input outside `scada-io` or a synchronous scan group (reference 7.5) | `task {task} is rt_required and reads {tag} from {source}` |
| CF-905 | An internal tag written by two tasks or by a task other than its own | `tag {name} is written by {a} and {b}` |
| CF-906 | A task priority at or above `realtime.io_priority` | `task {name}: priority {p} must be below {io}` |
| CF-910 | An unknown block type | `block type {type} does not exist` |
| CF-911 | A block parameter unknown, missing or out of range | `block {id}: {reason}` |
| CF-912 | A source that is both a pin and a tag | `{ref} is both a block pin and a tag` |
| CF-913 | A required input pin not connected | `block {id}: input {pin} is not connected` |
| CF-914 | Pin types do not match | `block {id}: input {pin} needs {type}, {source} is {other}` |
| CF-915 | A loop in the block graph | `blocks form a loop: {ids}; mark one source prev: true if intended` |
| CF-916 | An output driven twice | `output {name} is driven by {a} and {b}` |
| CF-917 | An output whose `task` is not the task of the program that drives it (section 9.2) | `output {name} has the task {t} but is driven from the task {u}` |
| CF-920 | A structured-text error; in this version, every `.st` file (section 9.3) | `{reason}`; in this version `structured text is not available in this version` |
| CF-921 | A `FOR` loop with non-literal bounds or more than 10,000 iterations | `FOR loop: {reason}` |
| CF-922 | An assignment to something the program may not write | `{target} cannot be written by program {name}` |

### 10.10 Tag set and limits (CF-10xx)

| Code | Rule | Message |
| --- | --- | --- |
| CF-1001 | More tags than `limits.max_tags` | `{n} tags, the limit is {limit}` |
| CF-1002 | More devices than the limits | `{n} devices, the limit is {limit}` |
| CF-1003 | An owner with more than 524,288 tags, or a ring capacity below twice its tags (tag database contract 5, 14) | `owner {name}: {reason}` |
| CF-1004 | A queue or owner name longer than 31 bytes | `name {name} is longer than 31 bytes` |
| CF-1006 | Two channels or two tasks with the same short name (section 12.3) | `{kind} {a} and {b} have the same short name {c}; rename one` |
| CF-1007 | More than 4,096 queues | `{n} queues, the limit is 4096` |
| CF-1008 | More than 1,023 owners | `{n} owners, the limit is 1023` |
| CF-1009 | More than 126 command queues consumed by one driver process (one wait set of 127 sources holds them, tag database contract 8.4) | `driver {name} consumes {n} command queues, the limit is 126` |
| CF-1005 | A service user that does not exist on the unit, uid 0, or two processes with one uid | `process {name}: {reason}` |
| CF-1010 | `heartbeat_check_ms` above 400 with a `retain_now` tag (D-62, #96) | `heartbeat_check_ms must be at most 400 in a tag set with a retain_now tag` |
| CF-1011 | Any other refusal of `scada::tag::validate` | `tag set: {reason}` |
| CF-1012 | The check mode of a protocol's driver (section 13.1) crashed, exceeded its limits or could not run; or the validation child (13.1) did, or root refused what it returned | `protocol {name}: the check could not run: {reason}`; for the validation child, `validation could not run: {reason}` |
| CW-1013 | Offline validation without the driver executable of a protocol: stage 7 not run; the result cannot be committed | `protocol {name}: not checked (driver not installed)` |
| CF-1016 | The expanded file of one process would exceed the limits of section 13.3 (size, nodes, depth) | `process {name}: the expanded configuration has {n} {unit}, the limit is {limit}` |
| CF-1014 | A task named `cmd` (its queues would be those of `scada-cmd`, section 12.3) | `task name cmd is reserved` |
| CW-1015 | A process needs more threads, descriptors or locked memory than the limits of its installed unit (`/usr/share/scada/unit-limits.json`, installed with the units by #105). Nothing writes a unit file at run time. The file is format 1: under `units`, one object for each installed service, holding `rtprio`, `memlock_bytes` and (0.62) `nofile`, integers, for the limits its unit sets. An absent key is a limit the unit does not set: a file without `nofile`, as before 0.62, gives no descriptor limit to check against, and is not refused. From 0.65 `scada-io --check` (stage 7) gives it for descriptors, as a warning: the estimate the process uses at its start (driver interface 13.1) against the limit this build installs in the unit (LimitNOFILE), not against an installed unit, which a drop-in may change; the start checks the process's own limit | `process {name} needs {n} {resource}; its unit allows {limit}` |
| CW-1017 | A `data_plane.processes` entry for a process the tree does not run (section 3; #136 c61.5, D-392). Stage 6 | `data_plane.processes.{process} names no process of the tree` |

A refusal of the tag-set builder names the configuration line that caused it:
the tag's definition, the channel file of an owner, `system.yaml` for data
plane settings.

## 11. Versioning and migration

Decision D-80.

- The **tree format** is the integer `format` of `system.yaml`, 1 for this
  contract; a tree without it is of format 1. A software version reads
  exactly one format; a tree of another format is CF-211.
- A change that adds an optional key or value, or accepts a reserved one, is
  a **contract minor version** (0.x now; 1.1, 1.2 after 1.0) and keeps the
  format. A tree that uses the addition is refused by older software as an
  unknown or reserved key, never misread.
- A change that makes a valid tree invalid, or changes what a valid tree
  means, is a **new format**, N + 1. It comes with a migration from N to N + 1
  in `libscada-conf`: a pure function from a tree of format N to a tree of
  format N + 1, which rewrites only the lines it must change and keeps
  comments elsewhere.
- After a software update (reference 14.2), `scada-conf` migrates the active
  tree step by step to its format and commits the result as a new version,
  authored by the update, with the migration steps as its comment, then
  validates it. If validation fails, the update's health check fails and the
  update rolls back (reference 14.2). `scadactl config migrate` stages a
  migration of a tree, for example an imported archive, for review like any
  edit (reference 12.4, 12.7).
- A protocol schema (Annex A) is versioned with the tree format: a change to
  it follows the same rules.
- History is never rewritten: older versions in the history keep their
  format, and a rollback to one is migrated again like an import.
- Until this contract is 1.0, format 1 may change only with a new version
  of this contract and of the corpus, without a migration; from 1.0 on, the
  rules above apply.

## 12. Tag set and `config_hash`

This section defines the input of the tag database: the tag-set definition
(`scada::tag::TagSet`, tag database contract sections 2, 5 and 14, D-26), which
`scada-conf` computes from a valid tree (#101). `config_hash` is computed by
`libscada-tag` from the tag set, exactly as tag database contract 5 and the
canonical encoding of `libs/scada-tag/README.md` say. This contract adds no
field to the tag set and no step to the hash.

### 12.1 What the tag set holds

| Part | From |
| --- | --- |
| `heartbeat_check_ms` | `system.yaml`, `data_plane.heartbeat_check_ms` |
| Processes: name, uid, heartbeat timeout, REALTIME | Section 12.2 |
| Owners: name, process, change ring capacity | Section 12.3 |
| Queues: name, producer, consumer, capacity | Section 12.3 |
| Tags: name, owner, type, flags RETAIN, WRITABLE_BY_COMMAND, RETAIN_NOW | Sections 12.4 and 12.5 |

Nothing else of the tree is in the tag set: addresses, scaling, poll groups,
alarm limits, logging, program logic and `retain_max_age` are not, so a change
to them leaves `config_hash` unchanged and is applied live (reference 5.5).

### 12.2 Processes

Decision D-73.

| Process | Service and user | In the tag set | REALTIME |
| --- | --- | --- | --- |
| `tagd` | `scada-tagd` | Always | No |
| `control` | `scada-control` | Always | Yes |
| `cmd` | `scada-cmd` | Always | No |
| `alarm` | `scada-alarm` | Always | No |
| `hist` | `scada-hist` | Always | No |
| `api` | `scada-api` | Always | No |
| `audit` | `scada-audit` | Always | No |
| `io` | `scada-io` | When `drivers/io/` has a channel | Yes |
| `drv-<protocol>` | `scada-drv-<protocol>` | When `drivers/<protocol>/` has a channel | No |

- The process name is the service name without `scada-`; the service user is
  the service name (`docs/install.md`, one system user per service). The
  install tree creates every service user of this table, also of services
  that are built in later phases, so that a tree can be validated on a unit
  from phase 2 on (#102).
- **uid.** The tag set holds numeric uids (D-26). `scada-conf` looks up the
  uid of each service user on the unit when it builds the tag set. A user
  that does not exist, uid 0, or two processes with one uid is CF-1005 (the
  D-26 note for phase 2). The uid is in the canonical encoding, so
  `config_hash` depends on the unit as well as the tree (section 12.8).
  Tests give the lookup a fixed table of users, so that a tree's hash is
  pinned in a test (#101). Ruled by the product owner (O-6).
- **Validation without a unit.** `scadactl config validate --offline` (and
  the same library call in the pipeline) runs every stage but the uid
  lookup, and reports no `config_hash`. Engineering machines use it.
- **A changed uid** makes a new version (section 13.2). Until that version
  is applied, a service whose uid changed cannot attach to the running
  generation (the tag database checks the uid): it waits, watching `active`
  as an idle driver does (13.7), and does not exit, so that it does not run
  into the restart limit of reference 14.4. `scada-conf` has no uid of its
  own in phase 2: root writes the store (section 13), so no uid change
  reaches it.
- The heartbeat timeout is `data_plane.processes.<process>.heartbeat_timeout_ms`,
  default 3,000 ms, and 500 ms for a REALTIME process (D-26).
- **Real time in phase 2.** Only `control` and `io` are REALTIME. Modbus
  workers run under the normal scheduler. Real-time protocol drivers and
  synchronous scan groups are a later minor version of this contract and of
  the driver interface contract together (ruling O-4; at common serial rates a 10 ms Modbus scan is not reachable:
  15 bytes take 8.6 ms at 19,200 bit/s).
- `scada-conf` is not in the tag set: it does not attach.

### 12.3 Owners and queues

Decision D-75.

**Short names.** Owner and queue names are at most 31 bytes (tag database
contract 1, 3), and the part of a queue name after its prefix is free text
there. Channel and task names (identifiers of up to 31 bytes) are therefore
shortened where they appear in owner and queue names:

```
S(kind, name, n) = name                                  if name has at most n bytes
                 = first (n - 9) bytes of name, "-", the first 8 hexadecimal digits
                   (lower case) of SHA-256(kind + ":" + name)          otherwise
C(channel) = S("channel", channel, 15)
T(task)    = S("task", task, 12)
```

- A short name depends on its own name only. Adding, removing, reordering or
  renaming one channel or task changes the owner and queue names of that
  channel or task alone.
- An identifier has no `-`, so a name kept whole and a shortened one cannot
  be equal. Two shortened names that are equal are CF-1006 ("channels {a}
  and {b} have the same short name {c}; rename one"); with 32 bits and the
  readable prefix the chance is small, and a collision is an error, never a
  silent merge.
- Protocol names are at most 10 bytes, so `drv-<protocol>.<C>` is at most
  30 bytes.
- `scada-conf` writes, with every committed version, the map from every
  generated name to what it stands for, with the version's `config_hash`
  (section 13.2). `scadactl` shows both, for example
  `drv-modbus.inverter-3f9a1c22 (channel inverters_field_north)`;
  `scada-tagd` and the tag database know only the generated names. Since the
  map is kept per version, older log records stay readable after a rename.

**Owners.** One owner is one writing thread (tag database contract 2, 13.2).
Every attached process has an owner named like the process, for the thread
that writes its process-level tags `sys.proc.<process>.*` (among them the
apply report of section 13.5); more owners follow its threads. The names
follow tag database contract 1.1, section 2: `<process>` or
`<process>.<writer>`, whatever the number of owners of the process. An
owner keeps its name when its process gains or loses other owners:

| Owner | Process | Thread | Writes |
| --- | --- | --- | --- |
| `<process>` | every process | Main thread | `sys.proc.<process>.*` |
| `control.<T(task)>` | `control` | The task's thread | The task's virtual, internal and interlock tags, AUTO request tags, tunable parameter tags |
| `cmd` | `cmd` | Its writing thread | Also manual tags, MANUAL request tags, mode and status tags of outputs, authority tags of areas |
| `alarm` | `alarm` | Its writing thread | Also alarm state tags |
| `io.scan` | `io` | The scan thread (reference 6.5) | The tags of every `scada-io` channel and their `sys.drv.*` and `sys.dev.*` system tags, and `<output>.failsafe` of local outputs |
| `drv-<protocol>.<C(channel)>` | `drv-<protocol>` | The channel's worker | Every tag of the channel's devices, their `sys.dev.<device>.*` tags, the channel's `sys.drv.<channel>.*` tags, and `<output>.refresh` and `<output>.failsafe` of outputs whose target is on the channel |

- An owner without tags is not created, except the process owner, which
  always has its `sys.proc` tags.
- `tagd` has its process owner and no other: `scada-tagd` writes
  `sys.proc.tagd.*` and no other tag (ruled by the product owner on #136,
  2026-11-29).
- **Ring capacity.** Each owner's change ring is sized from its own tag
  count: the next power of two of at least four times its tags, and at least
  1,024 entries (tag database contract 5, 8.3: at least twice), at most
  1,048,576 (CF-1003). A channel's `change_ring_capacity` overrides it. A
  channel of 100 tags then takes 32 KiB, not the 2 MiB of the tag database's
  default; 300 such channels take about 10 MiB, which keeps reference 5.8
  ("under 64 MB") (D-76).

**Queues**, each with the capacity of section 3. `<S>` is `cmd` for
`scada-cmd` and `T(task)` for a control task. A task named `cmd` (in any
case) is CF-1014, so that its queues cannot be those of `scada-cmd`:

| Queue | Producer, consumer | Exists when |
| --- | --- | --- |
| `cmd.<protocol>.cmd`, `result.<protocol>.cmd` | `cmd`, `drv-<protocol>` | The protocol has a channel with a point (operator writes and `READ_NOW`) |
| `cmd.<protocol>.<T(task)>`, `result.<protocol>.<T(task)>` | `control`, `drv-<protocol>` | A program of the task drives an output whose target is on a channel of the protocol |
| `cmd.io.<S>`, `result.io.<S>` | `cmd` or `control`, and `io` | As above, for `scada-io` |
| `events.cmd` | `cmd`, `audit` | Always |
| `events.control.<T(task)>` | `control`, `audit` | A program of the task drives an output (no audit, no action applies to AUTO writes, tag database contract 9.3) |
| `events.alarm` | `alarm`, `audit` | Always |
| `events.drv-<protocol>`, `events.io` | the driver process (its main thread), `audit` | From phase 5: the process has an output whose `on_shutdown`, `on_control_loss` or `on_generation_change` is not `hold`, or an output with `refresh`; it journals its own fail-safe writes after them (section 7.4) and the end of a refresh (driver interface contract) |

- **Sources.** The sources of a driver process are the `<S>` of its
  `cmd.<protocol>.<S>` queues: `cmd` when that queue exists, and `T(task)`
  of each task with a queue to it. Its expanded file lists them (section
  13.3), `cmd` first, then the tasks' short names in increasing byte order,
  each once; the list is empty when the process has no command queue, and
  then it runs no command thread. It holds at most 126 sources (CF-1009).
- Queues are per driver process and source, as reference 5.1 names them
  (`cmd.<driver>.<source>`). Inside a driver, one command thread consumes
  them and routes each request by its target handle to the channel's worker,
  whose order queue of `max_pending_writes` gives the isolation between
  channels: a full order queue answers `BUSY` (driver interface contract).
  This keeps the queue count small (two per source and driver, not per
  channel) and within one wait set of 127 sources (tag database contract
  8.4).
- The longest name is `result.<protocol>.<T>`: 7 + 10 + 1 + 12 = 30 bytes.
- Every queue has one producing thread: the main thread of a driver posts
  its event records, and its workers hand them to it.
- The consumer of the event queues is provisional: which service journals
  which record, and whether an AUTO write needs one record per request or
  per change of state, is decided with the command and audit services
  (phases 4 and 5, #83, D-66 g). A change of consumer is a tag set change and
  a minor version of this contract.
- A note for phase 3: a consumer of every channel's change ring
  (`scada-hist`, `scada-alarm`) meets the same 127-source limit of a wait
  set, and needs one waiter per 127 rings.

### 12.4 Tags from the tree

| Tag | Owner | Type | Flags |
| --- | --- | --- | --- |
| Point tag `<device>.<point>` | The channel's owner | `value_type` (section 4.7) | RETAIN if `retain`; WRITABLE_BY_COMMAND if the target of an output |
| Bit tag of a point | The channel's owner | BOOL | RETAIN if its `retain` |
| Internal tag | `control.<T(task)>` | `value_type` | RETAIN, RETAIN_NOW as given |
| Manual tag | `cmd` | `value_type` | RETAIN (default true, false for STRING), RETAIN_NOW as given |
| Virtual tag | `control.<T(task)>` | From `expr` | RETAIN if `retain` |

### 12.5 Generated tags

Decision D-79. Every generated tag name is checked against the 127-byte limit
(CF-403).

| Tag | Owner | Type | Flags | Values |
| --- | --- | --- | --- | --- |
| `<output>.mode` | `cmd` | INT64 | RETAIN, RETAIN_NOW | 1 AUTO, 2 MANUAL, 3 REMOTE (phase 11) |
| `<output>.status` | `cmd` | INT64 | none | 0 IDLE, 1 SELECTED, 2 EXECUTING, 3 OK, 4 FAILED, 5 BLOCKED (reference 8.1), 6 ACCEPTED_UNVERIFIED (section 7.2) |
| `<output>.req_manual` | `cmd` | the target's type | RETAIN | The value last requested in MANUAL |
| `<output>.req_auto` | `control.<T(task)>` | the target's type | none | The value last requested by logic |
| `<output>.refresh` | the target's channel owner | INT64 | none | Outputs with `refresh` only: 0 none, 1 active, 2 ended other than by a newer request executed OK, 3 active on an older value after a refused request (section 7.2) |
| `<output>.failsafe` | the thread that writes the target: the channel owner `drv-<protocol>.<C>` for a remote output, `io.scan` for a local one | INT64 | `retain`, `retain_now` for an output whose control-loss action is `safe` or `release`; none otherwise | Outputs with a `safe` or `release` fail-safe key. Bits 0 and 1 are the state of its fail-safe action: 0 no fail-safe action, 1 the action was written and answered OK, 2 the action is due and not yet confirmed, still being tried (it may not have reached the device), 3 the writer gave up (after `failsafe_max_refusals` refusals or a spent write limit; ruling R-11 as changed by the product owner). The state returns to 0 when the condition ends (driver interface contract 8.13.3). Bit 2 (value 4) is LATCHED, the fail-safe latch (section 7.2; D-401): 4 latched with no action, 5 latched and applied, 6 latched and pending, 7 latched and failed. A reader masks the bits: `value & 3` is the state, `value & 4` the latch. It is retained so that the latch outlives a restart; it depends on the action, not on `latch_after`, so turning the latch on or off does not change the tag set. Bit 2 is reserved until the driver interface contract version that carries out the latch (D-401): until then no writer sets it |
| `<output>.device_selected` | the target's channel owner | BOOL | none | Only for a target whose protocol declares a native select (none in phase 2): the device holds a selection |
| `sys.area.<area>.authority` | `cmd` | INT64 | RETAIN, RETAIN_NOW | 1 LOCAL_PANEL, 2 CLI, 3 WEB, 4 API, 5 MASTER (phase 11) |
| Interlock `<name>` | `control.<T(task)>` | BOOL | none | Section 7.3 |
| `<tag>.alarm.<id>` | `alarm` | INT64 | RETAIN | 0 normal, 1 unacknowledged, 2 acknowledged, 3 returned unacknowledged, 4 latched unacknowledged, 5 latched acknowledged, 6 shelved, 7 suppressed, 8 out of service (reference 10.2) |
| `<tag>.alarm.<id>.shelved_until` | `alarm` | INT64 (ns UTC, 0 if not shelved) | RETAIN | |
| `ctl.<program>.<block>.<param>` | `control.<T(task)>` | The parameter's type | RETAIN | Tunable parameters (reference 7.3) |
| `sys.proc.<process>.config_id`, `sys.proc.<process>.config_state` | `<process>` | UINT64, INT64 | none | The apply report (section 13.5, 13.6): `config_id` is the first 64 bits of the `config_id` the state refers to; `config_state` 0 loading, 1 applied, 2 refused, 3 running the old configuration while waiting for a generation change. A state counts only together with its `config_id` |
| `sys.proc.<process>.regions_refused` | `<process>` | UINT64 | none | Every process of 12.2 and every driver process: the regions of other processes it could not map at their latest look (tag database 3.3; `refused_now` of 2.2), each region once. Written when it changes, checked at every heartbeat of the main thread (a driver) or liveness check (`scada-tagd`); a process logs when it rises (D-271). Such a region reads as missing, so its process reads as down (the owner's ruling on #308) |
| `sys.proc.tagd.foreign_layout_processes` | `tagd` | UINT64 | none | The processes that hold the lock of their `proc` region in a generation whose header has another layout version (tag database 11.3; D-300, D-304), counted as (generation, process) pairs, so a process seen in two such generations counts twice; a process whose lock cannot be tried counts (D-45). As `scada-tagd`'s latest complete look found them, written when the count changes and at the first check; a look that cannot see a generation keeps what the one before found there, and does not write the tag. 0 on a system upgraded by the installation guide's step. A value above 0 means a unit of an older or newer build still runs on its old generation and must be stopped or restarted (installation guide, section 10) |
| `sys.proc.tagd.retain.<process>.failing` | `tagd` | BOOL | none | Every process of 12.2 and every driver process: true from a failed write of the newest retain file of any owner of the process, or a write whose result `scada-tagd`'s writer lost, until a write of it succeeds (tag database 12; D-402). False means only that no write has failed since `scada-tagd` started or since the last failed one was written again, not that the latest change is on disk: a reader takes a change as durable only when a later update still shows no failure. Written GOOD at `scada-tagd`'s first check of each generation and when it changes; BAD with OWNER_DOWN while `scada-tagd` is down, which a process that depends on its retained values takes as failing. True, with a record, when `scada-tagd` has no retain directory: nothing is kept. #613's fail-safe latch of a local output reads `sys.proc.tagd.retain.io.failing` |
| `sys.proc.tagd.retain.<process>.write_failures` | `tagd` | UINT64 | none | Every process of 12.2 and every driver process: the writes of the retain files of the process's owners that failed since `scada-tagd` started, a write whose result the writer lost included; 0 without a retain directory; a failed file is written again at most once a second, and each failed write counts. Written as `.failing` is |
| `sys.drv.<channel>.<name>`, `sys.dev.<device>.<name>` | the channel's owner (`io.scan` for `scada-io`) | As the driver interface contract lists | none | Per channel, per poll group of a channel, and per device (reference 6.3) |
| `sys.proc.<process>.<name>` of a driver | `<process>` | As the driver interface contract lists | none | Per driver process |

- For an expression alarm, `<tag>` is its `name`.
- The output's target is the point tag that write requests name; the
  feedback tag is a point tag of the device (reference 8.1).
- Driver system tags are listed, with their types, in the driver interface
  contract; `scada-conf` builds them by its rule: one set per process, per
  channel, per poll group of a channel (`period.<group>`), and per device,
  with the identity tags only for a device with `identify`. None is
  retained. Phase 2 has no scan-group tag (scan groups are reserved). The
  system tags of the services themselves (task cycle times, the real-time
  tier) are added with those services (phases 4 to 7), each a minor version
  of this contract.
- Adding or removing an alarm, an output or a tunable parameter adds or
  removes generated tags, and so restarts the data plane (section 12.7).

### 12.6 Agreement with tag database contract 1.1

- Names: tag names of at most 127 bytes of `[a-z0-9_.-]`, owner, process and
  queue names of at most 31 bytes, no owner name starting with `.`
  (contract 1). The grammar of section 2.1 is a subset.
- Queues: every `cmd.` queue has its `result.` queue (D-52); producer and
  consumer are different processes; every queue has one producing thread;
  capacities are powers of two up to 2,147,483,648 (contract 5).
- Owners: every owner is one writing thread (contract 2, 13.2); no thread
  writes the tags of two owners and no owner is written by two threads.
  An owner is named `<process>` or `<process>.<writer>` with a writer that
  is not empty (contract 1.1, section 2), and keeps its name when its
  process gains or loses other owners.
- Flags: `retain_now` only with `retain`; no STRING tag RETAIN or
  WRITABLE_BY_COMMAND (contract 5, 9.4, 12).
- `heartbeat_check_ms` at most 400 with a RETAIN_NOW tag (contract 12, D-62).
- Limits of contract 14: at most 1,000,000 tags, 1,023 owners (CF-1008),
  524,288 tags per owner, 1,024 processes, 4,096 queues (CF-1007); ring
  capacity 1,024 to 1,048,576 and at least twice the owner's tags (CF-1003).
- `scada-conf` calls `scada::tag::validate` on the tag set it built, and maps a
  refusal to the configuration line (CF-1011, #101). A check of this section
  that `scada-conf` already makes gives the more specific code first.

### 12.7 What changes `config_hash`

Any change to a part of section 12.1: adding, removing, renaming or retyping a
tag (also by a template change that reaches every instance, reference 12.2,
or by a new alarm, output or tunable parameter); moving a device to another
channel or a tag to another task (a new owner; retained values follow the
moved-tag rules of tag database contract 12); changing `retain` or
`retain_now`; a new or removed queue; a capacity; a heartbeat setting; a
service user's uid. Such a commit restarts the data plane (reference 5.5), and
the change workflow says so before the user confirms (reference 12.4, step 5).

The tag set is a pure function of the tree and the uid table. The order of
files, of entries in a file, and of keys in a map has no effect (the library
sorts, D-26), so `config_hash` is the same on x86-64 and ARM64 and after a
file is renamed or its entries reordered (#101).

### 12.8 `config_hash` across units, and `config_id`

What this means for an operator: **the same configuration tree gives
different `config_hash` values on two units whose service users have
different uids.** Users are created at installation (`systemd-sysusers`), so
two units installed differently, or a replacement unit, can have other uids.
`config_hash` says only "this generation of the data plane on this unit was
built from this tag set"; `scada-tagd` uses it to decide whether a restart can
reuse a generation, on the same unit (tag database contract 11.1). Two units
showing different `config_hash` values may run the same tree.

Where configurations are compared across units, `config_hash` is not used:

| Place | What it compares | Identity used |
| --- | --- | --- |
| Upstream sync (reference 9.6, phase 10) | Which configuration a historian partition or journal batch was recorded under | `config_id` below, with the unit id |
| Backup, restore and cloning (reference 12.7) | Whether an imported archive is the tree it claims to be; which version is active on a replacement unit | The archive's signature and the version id it carries (reference 12.7), and `config_id`. The replacement unit computes its own `config_hash` after the import |
| Node link manifest (reference 17.3, phase 11) | Whether the master's imported tag definitions still match the slave's exports | The manifest hash of the node link contract, over the exported tags (names, types, units), which holds no uid. That contract defines it |
| `scadactl`, the system page | Which configuration a unit runs | `config_id` and the version id; `config_hash` is shown as a data-plane detail |

**`config_id`** is the unit-independent identity of a tree: the SHA-256 of the
encoding `text "scada-config-tree", u32 1 (encoding version)`, then for each
file of the tree in byte order of its path, `text path, u64 length, bytes`
(integers little-endian, text as a 32-bit length and its bytes, as in the
canonical encoding of the tag set).

- Paths are relative to the root of the tree, with `/` as separator, sorted
  as bytes.
- It covers every byte of every file of the tree (section 1), so a change of
  a comment changes it, and so does the same text saved with other line
  ends (CRLF and LF are both allowed): it identifies a tree, not its
  meaning. Archives and the version store keep files byte for byte.
- File modes, owners and times are not covered; links cannot occur
  (section 1). The files `scada-conf` writes beside a tree (section 13.2)
  are not covered.
- `scada-conf` stores it with each committed version (section 13.2).
- Ruled by the product owner (O-6), together with the
  unit-dependent `config_hash`.

## 13. Apply: how a committed tree reaches the services

Decision D-100. **Review by a person** (restart behaviour). This section is
owned here and is the one text of the apply; the driver interface contract
cites it and adds only what a driver does inside a step. It fixes where
versions live, how one becomes active, who starts a generation change, what
each service does at each step and after a power cut, and what the apply
reports. #102 builds it.

**Who `scada-conf` is in phase 2** (ruled by the product owner on #102,
2026-11-30, section 15.1). Only root changes the configuration. There is no
resident configuration service, no socket and no group for configuring:
`scadactl config validate | stage | diff | commit | rollback | history`
runs as root and does the work itself through `libscada-conf`. Two
oneshots, run as root at boot, do what this section gives `scada-conf` at
its start, split by whether a service must run for it:

- `scada-conf --recover`, ordered before every service: the store only. It
  removes `.tmp` and `.del` entries (`staging.tmp/` and `rechecked.tmp/` among them, 13.2), records `not applied` (13.4),
  completes a switch back left `reverting` or `reverting_at_boot` (13.5),
  makes the first commit of a unit (origin `initial`, 13.5), and so leaves
  `active` naming a whole version before `scada-tagd` reads it. It waits
  for no report and runs no validation but that of the first commit, whose
  tree holds no channel, so a boot is never held for a long validation.
- `scada-conf --observe`, ordered after `scada-tagd` (and with the
  drivers), holding the store lock: what needs reports from the services,
  and the automatic commits that may need a long validation. In this
  order:
  1. an `apply.json` left `started` (also the first commit of
     `--recover`) is observed again for 30 s (R3, G5) and recorded, and a
     refused G2 is switched back (13.5);
  2. the switch back at boot of a version `scada-tagd` refused (13.5);
  3. the automatic commits of a changed uid, a changed expanded format or
     changed generated tags (13.2, 13.3; D-271), each validated through
     stage 7 from a copy of the active tree, `rechecked.tmp/` (13.2), and its
     apply observed, with a NOTICE of its own `MESSAGE_ID`. The generated
     tags are compared when the validation child's executable is not the
     one the active version's `validator` record names (its device, inode,
     size and modification time), or the version has no such record (made
     before 0.21) or one that cannot be read. The active tree is then
     validated by this build through the validation child, into a private
     directory and without the checks of stage 7, and the tags of the tag
     set it makes are compared, by name, owner, type and flags, with those
     of the stored `tag-set.json`. Any difference is a reason, logged at
     NOTICE as `generated tags changed:` with the counts and the first
     names. A start whose validator is the recorded one validates nothing
     here. The commit has origin `generated` and comment "generated tags
     changed", and it folds with a uid or format change into one commit
     whose comments it joins. Its refusal, and an active tree this build
     refuses when looked at for this, is status 4 with an ERROR of its own
     `MESSAGE_ID`. A validator that cannot be looked at is not compared
     (WARNING);
  4. the check after a driver update (13.1).

  The first step that ends with a status other than 0 (below) ends
  `--observe`, and the steps after it do not run; that status is the exit
  status. So a version `scada-tagd` refused at boot with no target (3), or
  a switch back that could not be recorded (5), is never committed again
  by an automatic commit of step 3, and the check of step 4 waits for the
  next start. A result still `incomplete` after its 30 s stays so until
  `scada-tagd` recovers (13.5). A uid change moved to `--observe` (ruled by the lead on
  #102, 2026-12-03): a service whose uid changed waits for its version
  (13.2) whichever oneshot commits it, and `--recover` stays short.

**Exit status of the oneshots.** `--recover` exits 0 when the store is
whole and `active` names a version, and 1 otherwise (a store it cannot
read, a first-start tree that does not validate), with the reason logged;
it is not restarted. `--observe` exits:

| Status | When | Restarted |
| --- | --- | --- |
| 0 | Every step done, a result recorded (`incomplete` included) | no |
| 1 | A failure of the oneshot itself (the store, the lock, memory) | yes, `Restart=on-failure` |
| 2 | The check after a driver update refused the active version (13.1) | no |
| 3 | A version `scada-tagd` refused at boot, and no version to go back to (13.5) | no |
| 4 | An automatic commit refused, or the active tree refused by this build when looked at for changed generated tags: `active` stays as it is (13.2, 13.3; D-271) | no |
| 5 | A switch back at boot whose history entry could not be written: nothing moved (13.5) | no |

Statuses 2 to 5 are listed in the unit's `RestartPreventExitStatus=`, so
the unit shows failed without a restart loop. Each is logged at ERROR with a
`MESSAGE_ID` of its own (listed in `services/scada-conf/README.md`), so that
a journal query finds it. A crash or a kill (a signal) is restarted.

Both oneshots are ordered after `systemd-sysusers.service` and
`systemd-tmpfiles-setup.service`, so that `scada-check` and the store's
directory exist. `--recover` is ordered before `scada-tagd` and every
service. `--observe` has `Wants=` and `After=` `scada-tagd.service` (not
`Requires=`, so that a failing `scada-tagd` does not stop it from recording
`incomplete`) and `Restart=on-failure` with `RestartSec=5s`. `--observe`
exits 0 once it has recorded a result, `incomplete` included, so
`Restart=on-failure` restarts it only after a crash or a kill, never in a
loop on a hung `scada-tagd`; its `TimeoutStartSec=` covers the wait for the
store lock, the 30 s of observation, an automatic commit (the validation
child's wall-clock limit of 640 s, each protocol's check and the 30 s of its
own observation) and the checks after a driver update (13.1), computed from
the build's limits as the help text of `scadactl` computes its lock times,
and a start that passes it is a failure, so the next start does the work
again. `--recover` has no `Restart=`.
`Restart=` on a oneshot needs systemd 244; MBox needs systemd 250 or newer
(`docs/install.md`).

**The units** (`deploy/systemd/scada-conf-recover.service`,
`scada-conf-observe.service`) run as root, `Type=oneshot`, with
`NoNewPrivileges=yes` (the children drop to `scada-check` with
`setresuid` and need no gain of privilege), `ProtectSystem=strict` with
`ReadWritePaths=/var/lib/scada/conf /run/scada`, and a capability bounding
set of only what they use: `CAP_SETUID`, `CAP_SETGID`, `CAP_CHOWN`,
`CAP_FOWNER`, `CAP_FSETID`, `CAP_DAC_OVERRIDE` (which covers reading and
searching too) and `CAP_KILL`. They have no private `/run` and no PID namespace of their own
(`PrivateTmp=yes` is allowed, `PrivatePIDs=` is not): the host lock of
13.1 and the files in `check/` must be in one mount and PID namespace with
every other process that checks (D-203), and each unit file says so in a
comment. `/run/scada` is created by the tmpfiles line
`d /run/scada 0755 root root -`. The step tables of 13.5 name which of the
two does each row. In this section
"`scada-conf`" names that code, in whichever process runs it. The command
that commits observes its own apply (R3, G5); if it is killed before the
result, the next `scada-conf --observe` or the next command that takes the
store lock finishes the record from `apply.json` (13.4). The author of a
commit is the real uid of the process, mapped to a user name; nothing is
taken from the environment (no `SUDO_USER`). The API of a later phase may
bring a service and its own permissions; until then this is the form of
phase 2.

### 13.1 Validation with the protocols

`scada-conf` does not link the protocol libraries (D-81: a protocol is
linked into its own driver executable only; a later protocol may carry a
licence or a fault that must not reach `scada-conf`). Stage 7 of validation
(section 1.4) instead runs, for each protocol that has a channel, that
protocol's driver executable in its check mode:

```
scada-drv-<protocol> --check      (and scada-io --check): the expanded file on descriptor 3, no path argument
```

- The check mode loads the expanded file (13.3) with the same loader the
  driver uses at run time, runs the protocol's `configure` and `plan` on
  every channel, writes its diagnostics to standard output in the line
  form below, and exits 0 (accepted), 1 (refused) or 2 (it could not run,
  a file on descriptor 3 that does not load included). It attaches to
  nothing, opens no device, port or socket, reads no secret and writes no
  file.
- `scada-conf` runs it as a child process of its own, so that a crash or
  a blow-up of memory in a protocol's check takes down the child and not
  the caller. **The child runs as the unprivileged system user
  `scada-check`** (ruling C-3 as amended by the product owner on
  2026-11-30, section 15.1), never as root. `scada-check` has no login and
  no home directory and is not in group `scada`, so it can read neither
  the version store nor the tag database; `deploy/sysusers.d` creates it
  (`u scada-check - "MBox configuration check" - -`). **Before the fork**
  `scada-conf` looks up `scada-check` and refuses (CF-1012) if the user
  does not exist, if its uid or gid is 0, or if its gid is that of `scada`.
  **The drop**, in the child after `fork` and before `exec`, in this order:
  1. close every descriptor but those of the inputs and outputs below
     (`close_range`);
  2. set the resource limits below, each with its soft limit equal to its
     hard limit but `RLIMIT_CPU`, whose hard limit is one second past its
     soft limit (0.68), and `RLIMIT_CORE` 0;
  3. `setgroups(0, NULL)`, `setgid` and `setuid` to `scada-check`;
  4. `prctl(PR_SET_PDEATHSIG, SIGKILL)` (a change of uid clears it), then
     check that `getppid()` is still the parent that forked it, and exit if
     not: a parent that ended before step 4 would leave the child unwatched;
  5. `prctl(PR_SET_NO_NEW_PRIVS, 1)`, so that file capabilities and
     set-user-id bits of an executable are not gained;
  6. verify: the real, effective and saved uid are `scada-check`'s
     (`getresuid`), and so are the real, effective and saved gid
     (`getresgid`); `getgroups` returns 0; the effective,
     permitted and ambient capability sets are empty (secure bits could
     keep them across the change of uid); and `setuid(0)` fails.

  If any step fails, the child exits before `exec`, and the caller reports
  CF-1012 for that protocol: a checker never runs as root. Its inputs come
  only through descriptors the parent opened: the expanded file as
  descriptor 3, read-only, not as a path, on a file of mode 0400, so that
  the check can neither write it through descriptor 3 nor open it again
  for writing (`RLIMIT_FSIZE` 0 refuses a write too); standard input is `/dev/null`;
  standard output and standard error are the parent's pipes; the child
  opens no path of the store. The executable is named by its absolute path
  in the install tree. The check child's limits: `RLIMIT_FSIZE` 0 (it can
  grow no file), `RLIMIT_NOFILE` 16, `RLIMIT_DATA` 512 MiB,
  `RLIMIT_CPU` 10 s soft and 11 s hard, and `RLIMIT_NPROC` 1, so that it
  starts no process of its own, and none that could leave its process
  group and outlive the kill. At the soft CPU limit the kernel sends
  `SIGXCPU`, which ends the check (CF-1012 "it exceeded its CPU limit of
  10 s"); the kernel counts that CPU by its tick samples, so the CPU time
  `wait4` reports can be well short of it on a loaded unit, and the signal
  alone names the limit. A check that catches, ignores or blocks `SIGXCPU`
  runs on to the hard limit, where `SIGKILL` ends it ("it ended by
  signal 9", as every `SIGKILL` the parent did not send): the containment
  bound is 11 s of CPU, inside the 30 s of wall-clock time below. The
  child's signal mask is emptied before `exec`, so a parent that blocks
  `SIGXCPU` cannot pass the block on. The validation child's CPU limit is
  split the same way (D-205's value soft, one second more hard). Each makes
  itself non-dumpable (`prctl(PR_SET_DUMPABLE, 0)`) first in its mode,
  after `exec`, which resets the flag: the kernel ignores `RLIMIT_CORE`
  for a `core_pattern` that pipes to a helper, and a `SIGXCPU` end must
  start no dump helper. Test 22 allows that one `prctl` and no other, and
  runs as root, since only a tracer with `CAP_SYS_PTRACE` can still see
  what a non-dumpable check's opens gave; the check it traces drops to the
  check user as stage 7 does.
  `RLIMIT_NPROC` counts every process of `scada-check` on the host,
  so the children run one at a time on the host, not only within one
  `scada-conf`: from before the fork until the child is reaped, the parent
  holds an exclusive `flock` on `/run/scada/check.lock` (made by the first
  caller, mode 0600, root's; a file that is not a regular file of the
  caller with no group or other permission is refused, so that no other
  user can hold it), and a commit, an offline validation and a boot-time
  oneshot therefore never start two children at once. `/run/scada` is made
  at boot by the tmpfiles line of 13.2, and by `scada-conf` itself, as
  root, mode 0755, owner root, if it is missing; one that exists must be a
  directory of root's that no group or other user may write, or
  `scada-conf` refuses before any check. A stage-7 check holds the lock
  from before its file is written until the file is removed. `check/` and
  the lock are in one mount namespace: every `scada-conf` on the unit sees
  the same `/run/scada` and `/var/lib/scada/conf`, so that the lock covers
  every check's file and the pid in a file's name is one the sweep below
  can test (a unit file that gives `scada-conf` a private `/run` or a pid
  namespace of its own would break both). A child that waits
  for the lock more than 60 s is not started, and the caller reports
  CF-1012 "it could not start: another check is running", not a fault of
  the driver. The check child runs in a process group of its own, which
  `scada-conf` kills with `SIGKILL` after 30 s of wall-clock time, so that a
  loaded unit does not refuse a valid tree; the environment is empty.
  Standard error is read up to 64 KiB into the log of `scada-conf` and never
  parsed; a CF-1012 for a check that started ends with "; its standard
  error is in the log", which points the operator there. The child
  attaches to nothing and the check mode opens no port, socket, GPIO or
  IIO file and reads no secret. Test 22 checks each of these; tracing the
  system calls of a real check mode, to show that it opens no socket or
  device, is a test of that driver's check mode (#104 for the first),
  since a test checker opens none (D-203).
- **The validation child.** `scadactl config` validates an untrusted tree
  (stages 1 to 6) in a child of its own too, so that a tree that exhausts
  memory fails the command and nothing else. It ends before the check
  children start: stage 7 runs in the parent, on the expanded files the
  validation child returned. It drops to `scada-check` by the same steps
  and with the same rules for descriptors; only those are shared with the
  check child, and `RLIMIT_NPROC` 1 and the host lock above as well. Its other
  resource limits are its own, recorded
  with measured figures in `docs/decisions.md` by #102, not the check
  child's 512 MiB, 10 s and 30 s. Its input is the tree to commit:
  `staging/`, or for an automatic commit or a rollback `rechecked.tmp/`
  (13.2), each
  belonging to root with group `scada-check` (that group alone, not
  `scada`; modes in 13.2), or the first-start tree the package installs
  (13.5), readable by every user; the parent opens it and passes the child that descriptor,
  which it reads with `openat` and the rules of stage 1. It writes nothing
  to disk: it streams its results to the parent through one pipe, as
  parts each with its own bound: the diagnostics (the bounds of the check
  child's output, 13.1), each expanded file (64 MiB, 13.3), `tag-set.json`
  (the bound of its reader, 320 MiB, `libs/scada-tag/README.md`) and
  `tag-set-names.json` (the bound of its reader, set by #102 with the
  child's limits). A part over its bound, or a stream that ends early, is
  CF-1012 and nothing is committed. The parent reads each part again with its
  own strict parser before it writes the files of the version itself, so
  the child's output is outside input to it. A child that fails, or whose
  output the parent refuses, gives one CF-1012 at `system.yaml` 1:1 with
  the message `validation could not run: {reason}`, `{reason}` worded as a
  check's (`it ran past its wall-clock limit of 300 s`, `it exited with
  status 2`), or naming what the parent refused (`its output was refused:
  {why}`, `its report was refused: {why}`, or the check of the parent that
  failed). That CF-1012 is the whole report: the child's diagnostics, if
  any, are not shown.
- **A test build.** When the calling process is not root (a developer's or
  a CI build running as an ordinary user), the change of uid of step 3 is
  skipped, the child runs as the caller's uid, and `scada-conf` logs that
  it did so. The skip is decided only by the caller: its real and
  effective uid are both other than 0 and its permitted capability set is
  empty. A root caller, or one holding any capability, always drops and
  fails closed if it cannot; no build setting or option turns the drop
  off. The other steps run in every build, step 6 verifying the caller's
  uid and gids instead. A test build takes a host lock of its own, never
  `/run/scada/check.lock`: `scada-check-test.lock` in `$XDG_RUNTIME_DIR`
  if that is a directory of the caller's that no one else may write, else
  in `scada-check-<uid>`, a directory of the system's temporary directory
  made mode 0700 and refused if it is not the caller's alone, so that no
  other user can make or hold it first. The file stays where it is, as
  unlinking a lock another process may be taking would let two hold it. A test build is allowed only to the tests and
  to a `scada-conf` not built for release: a release `scada-conf` run by
  a caller that is not root refuses before it checks anything, once, with
  "scada-conf validation with checks must run as root" (C-1: root only),
  not with a CF-1012 for each protocol. The test of the drop itself runs
  as root, under `ctest --preset root`.
- **No sandbox in phase 2** (ruling C-3). The child has no Landlock
  ruleset, no namespace and no seccomp filter. Because it runs
  unprivileged, the limits above hold: an unprivileged process cannot raise
  a hard limit, so a fault in a protocol's `configure` or `plan` cannot
  escape them, and the child cannot write the store, the tag database or
  any file it does not own. It can still read world-readable files and
  open sockets. This is the known risk of phase 2, accepted by the owner;
  confinement beyond the drop is to be decided again with the API or in
  phase 4.
- **The line form of its output.** UTF-8 lines, each ending in a line feed,
  of tab-separated fields:
  - `<code>\t<file>\t<line>\t<column>\t<message>`: a diagnostic. `code` is
    `CF-NNN` or `CW-NNN`, with NNN from 650 to 699 (the protocol's codes,
    listed in its annex) or from 641 to 649 (the shared driver
    framework's, 10.6), or exactly `CW-606`, `CW-608` or `CW-609` (the framework's
    warnings from the block plans, 10.6; never as `CF`); `message` is not
    empty.
  - `note\t<kind>\t<file>\t<line>\t<column>\t<detail>`: a note of the
    diagnostic before it (section 1.4, "from <kind> <file>:<line>:<column>
    (<detail>)"); `kind` is not empty, `detail` may be. A note comes after a
    diagnostic or another note.
  - `more\t<n>`: n diagnostics, n from 1, that the check found but did not
    write for a limit; notes are not counted. It is the last line if
    present.
  - `file` is a name of the `files` table of the expanded file on
    descriptor 3, or empty for no place, with `line` and `column` then both
    `0`; otherwise both are decimal numbers from 1 without leading zeros.
  - In `file`, `message`, `kind` and `detail`, a backslash, a tab, a line
    feed, a carriage return and every other C0 control character, DEL and
    C1 control character are escaped: `\\`, `\t`, `\n`, `\r`, and `\xHH`
    (two lower-case hex digits) for the code point U+00HH. Those characters
    never appear raw, and no other escape is accepted, so that no line and
    no field can be forged.
  - Every CF line comes before every CW line, so that a `more` after exit 1
    follows at least one written error. Exit 0 has no CF line; exit 1 has
    at least one.
- Its standard output is outside input to `scada-conf`: at most 1 MiB and
  10,000 lines of at most 4 KiB with the line feed, read by a strict line
  parser that is a fuzz target (section 14). An output over a limit, a
  line outside the form above, a code outside the protocol's range and the
  framework's (CF-641 to CF-649, CW-641 to CW-649, CW-606, CW-608, CW-609,
  10.6), `CF-606`, `CF-608` or `CF-609`, or an exit status
  that disagrees with the lines (exit 0 with an error line, exit 1 with
  none) is CF-1012, and so is exit 2 whatever was written. A framework code
  is accepted and reported as it is, not as CF-1012. Diagnostics the check
  counted in `more` are counted as errors after exit 1 and as warnings
  after exit 0. CF-1012 and CW-1013 stand at `system.yaml` line 1,
  column 1.
- **The files it checks.** Stage 7 writes the expanded files, with the
  `config_hash` of stage 6, to a private directory of `scada-conf`,
  `/var/lib/scada/conf/check/` (mode 2750, owner root, group
  `scada-check`, set before each check whatever the umask; a link in its
  place is refused), each check's file under a name of its own,
  `<process>.<boot id>.<pid>.<n>.json`, so that two `scada-conf` processes
  never share one, mode 0400, and removed when its check ends, however it
  ends. What a process that died left is removed before each check, under
  the host lock: a file of another boot, or of a pid that no longer runs;
  the boot id keeps a pid used again after a reboot from passing for the
  old one. `scada-conf --recover` empties `check/` at boot. It runs each
  check on that file; commit step 1 writes the same bytes into the version. The
  check therefore reads exactly the bytes the driver will read.
- The address-space and time limits are build settings (#102): 512 MiB and
  10 s of CPU in a release build; the sanitizer builds set no data limit,
  since a sanitizer reserves address space beyond any useful bound; this is
  fixed when `scada-conf` is built, and nothing selects it at run time.
  `RLIMIT_FSIZE` is 0 and `RLIMIT_NPROC` 1 in every build. No program built
  with a sanitizer runs as a check child: a sanitizer's runtime writes a
  file as a process starts (ThreadSanitizer) or starts a process at exit
  (LeakSanitizer), which those limits refuse, and turning that off would
  hide what the build is for. In the sanitizer builds the tests of stage 7
  run a checker built without one, and a driver's check mode is tested
  there in its own process, called directly by a unit test, not as a child
  (D-203). 512 MiB
  holds the largest expanded file 13.3 allows: its loader alone needs a
  data limit of 320 MiB for the file of the most nodes (D-192), before
  `configure` and `plan` run.
  A crash, a time-out or exit 2 is CF-1012 for that protocol: the tree is
  not committed, and the other protocols are still checked.
- **After a driver update.** `meta.json` records, per protocol, the build
  of the driver executable that checked the version. At boot
  `scada-conf --observe` compares it with the installed executables, and
  so does the next commit; an update without a reboot is therefore checked
  at the next commit or the next boot, whichever comes first; for a protocol
  whose driver changed it runs the check again on the active version. If
  that check fails, the update is reported failed and is to be rolled back
  (reference 14.5), so the old driver keeps running the tree it checked.
  "Reported failed" is: each refusal logged at ERROR with its diagnostics
  and the protocol named, and `--observe` exiting 2, which its unit does not
  restart (section 13), so the unit shows failed. The store is not
  changed.
  **A known gap:** because the check runs at the next commit or boot, the
  update's own health check (section 11) does not see it; tying the two
  together is left to #102's last slice or a later issue. The claim above therefore
  reads: a tree is never refused by the build of the driver that checked
  it.
- What only a protocol knows (a native select and its window, an address
  the protocol cannot write, a block plan that cannot be made) is therefore
  refused before the commit, with the file and line of the configuration
  and a code of CF-650 to CF-699 (listed in the protocol's annex), or of
  CF-641 to CF-649 for the shared driver framework (10.6).
- Because the check reads the bytes the driver will read, a tree that
  `scada-conf` accepts is never refused by a driver on account of its
  configuration (the round trip is tested, 13.3).
- Offline validation (`--offline`, section 12.2) runs stage 7 only where the
  driver executables are installed; elsewhere it reports CW-1013 ("stage 7
  not run for protocol P") and the result cannot be committed. A commit on
  the unit always runs stage 7. Offline, the uids are not looked up, so the
  expanded files carry `config_hash: null`; the check mode does not read
  the hash.

### 13.2 Versions and the files beside a tree

```
/var/lib/scada/conf/
  versions/<n>/                     one complete committed version; <n> counts up from 1
    tree/                           the configuration files of section 1 (config_id covers these)
    meta.json                       version id, parent, author, time, comment, config_id, config_hash, format
    tag-set.json                    the tag set of section 12, in the format below
    tag-set-names.json              the map of generated names (section 12.3), with config_hash
    validator                       the validation child's file identity, read before it validated this version (13, step 3; D-271); none before 0.21
    expanded/<process>.json         one per process that loads configuration (13.3)
    signature                       phase 10 (reference 13.5)
  active -> versions/<n>            symbolic link to the active version
  apply.json                        the state of the last apply (13.6)
  history, history.1                the record of commits, appended only (below)
  lock                              held by the one `scadactl config` or `scada-conf` oneshot that runs
  staging/                          the staged tree being edited (reference 12.4)
  staging.tmp/                      a new staged tree while `stage` writes it, then the old one (below)
  rechecked.tmp/                    a copy of a stored tree while an automatic commit or a rollback validates it (below)
  check/                            the files of stage 7's checks while they run (13.1)
```

- **Where the active tree lives.** The root file system is read-only
  (reference 4.4, 14.5) and everything that changes at run time lives under
  `/var/lib/scada`. The versions and the active link are therefore there.
  `/etc/scada` is installed by the package as a symbolic link to
  `/var/lib/scada/conf/active/tree`, so that reference 4.4 ("active
  configuration files") still names the active tree. Ruled by the product owner (O-5).
- **Version store.** Reference 12.4 says the store "should be a Git
  repository". This contract uses plain version directories instead. Git as a
  program is GPL-2.0, which `CLAUDE.md` does not allow until the licensing
  decision, and as a library it would be a new dependency whose writes do
  not sync the way reference 14.5 needs. History, diff and rollback are
  done by `scada-conf` over the version directories. A version is never
  changed after it is written; a rollback is a new version whose tree
  equals an older one. Ruled by the product owner (O-11).
- **`tag-set.json`** is in the tag-set file format of
  `libs/scada-tag/README.md`: the JSON format of phase 1, made permanent
  (ruled by the product owner on #136, 2026-11-29).
- The files beside `tree/` are written by `scada-conf` only. They are not
  configuration: not validated as such, not in `config_id`, never edited by
  hand.
- **Retention.** Versions are never changed, but old ones are removed:
  `scada-conf` keeps the newest `conf.keep_versions` versions (section 3,
  default 50) and always the active one, the newest one whose
  `config_hash` is that of the `current` generation (13.5 needs it), and
  the target a switch back at boot from the version active at the time of
  the commit would choose:
  the newest version other than the active one whose result was `applied`
  or `late` and that no `switch_back` entry names as refused (13.5; ruled
  by the product owner, 2026-12-03, and 0.17). It may be older than the
  newest `applied` or `late` version, and a version refused at boot is not
  kept as a target. While a switch back is unfinished (`reverting` or
  `reverting_at_boot`), it also keeps that switch back's target, the
  version `apply.json` names in `revert_to`, with the unfinished apply's
  own version and the one before it. It removes the others after a commit,
  oldest first.
  **History rotation** never makes a version refused at boot a target
  again: its result entry is always older than any `switch_back` entry
  naming it (recovery records the result before a switch back at boot can
  run, 13.5), and rotation drops the oldest entries first, so the result
  leaves the history no later than the `switch_back` entry. A version whose
  `switch_back` entry has rotated out has no `applied` or `late` result
  left either. No record outside the history is needed. A version is removed in
  two steps, so that a power cut never leaves half a version under its own
  name: `versions/<k>` is renamed to `versions/<k>.del`, `versions/` is
  `fsync`ed, then `<k>.del` is removed. A version that a refused apply left
  (13.5) is kept like any other until it falls out of the newest
  `conf.keep_versions`.
- **Version numbers are never reused.** The next version is one more than
  the highest number found in `history`, `history.1` or `versions/`
  (`<n>`, `<n>.tmp` and `<n>.del` alike), so a number that retention or a
  power cut removed is not given again, and the history never names two
  trees by one number.
- **History.** `history` is the record of commits in phase 2 and until
  `scada-audit` (phase 4) records them (ruled by the product owner, section
  15.1); `scadactl config history` reads it. Each commit, rollback and
  automatic commit writes two entries:
  - a **`started` entry**, written and `fsync`ed after commit step 2 and
    before step 3, so before the link moves: the version, its parent, the
    author (uid and the user name it maps to), the time, the comment, the
    kind of apply, the processes not installed (13.6), the warnings of the
    validation and the origin. If the append fails, the commit is refused
    with nothing moved: the new version directory is removed by way of
    `<n>.del` and neither `apply.json` nor `active` is touched;
  - a **result entry** for that version, once the apply has a result
    (13.6): the version, the time, the result, the time each process took,
    whether it was recorded "after restart", the version a switch back went
    to (13.5), and the last version known to be good (the newest whose
    result was `applied` or `late`). The result is written and `fsync`ed
    before the command reports. There is at most one result entry per
    version: whoever finishes the record (the command, `--recover`,
    `--observe` or a later command, 13.4) first looks for one and writes
    none if it is there, so recovery never writes it twice.

  The origin of a `started` entry is one of `commit`, `rollback` (with the
  version restored), `uid`, `format`, `generated` and `initial` (automatic
  commits for a changed uid, a changed expanded format, changed generated
  tags and the first start); a switch
  back after a refused G2 is not an origin but the result `failed` of the
  refused version, with the version it went back to. A third kind of entry,
  **`switch_back`**, records the switch back at boot of 13.5: the refused
  version, the version gone back to, the time, the `boot_id` of the boot
  and the reason. It is written at most once per boot, and is looked for
  before it is written, as a result entry is.
  **Format versions.** Each record kind (`meta.json`, `apply.json`, a
  history line, `refused.json`) keeps a `format_version` of its own. A
  record is written in version 2 only when it uses what version 1 lacks:
  an `apply.json` in state `reverting_at_boot` or `switched_back`, and a
  `switch_back` history line. Every other record stays version 1, so a
  build from before 0.16 still reads a store that has had no switch back
  at boot, and a rolled-back build is never locked out of it. A reader
  takes versions 1 and 2. **Framing.** Each entry is one line: a
  JSON object in the subset of 13.3, ending in a line feed, written with
  one `write` and then `fsync`ed. Bytes after the last line feed (an append
  a power cut cut short) are not an entry; the next append first truncates
  the file to its last line feed, which removes no entry that was ever
  reported. **Rotation.** Before an append would take `history` past
  4 MiB, `history` is renamed over `history.1` (dropping the older
  `history.1`), the directory is `fsync`ed, and a new `history` begins. An
  entry is never edited; rotation drops the oldest file past the bound.
- `staging/` is replaced whole by each `scadactl config stage`, never edited
  in place: the new tree is written into `staging.tmp/` with the rule of
  commit step 1 (each file written, `fsync`ed and closed, then each
  directory `fsync`ed, deepest first), with its final owner and modes
  (below) before a byte is written; then `staging.tmp` and `staging` swap
  names in one step (`renameat2` with `RENAME_EXCHANGE`; a plain rename
  when nothing was staged yet), the store's root is `fsync`ed, and the old
  tree, now `staging.tmp/`, is removed. So a power cut leaves the old or the
  new staged tree under `staging/`, whole, never none and never a mix.
  `stage` and `scada-conf --recover`, and every command that runs recovery
  under the lock, remove a `staging.tmp/` they find. The store's file
  system must support `RENAME_EXCHANGE` (D-208); `stage` refuses where it
  does not. A staged edit is not a version until it is committed.
  `staging/` lies inside the set-group-id store, where a new entry would
  get group `scada`, which the dropped validation child (13.1) cannot
  read. So `staging/` and every directory under it are mode 2750, owner
  root, group `scada-check`, set with `chown`, and every file in it is
  `fchown`ed to group `scada-check`, mode 0640, before it is written; so are
  `staging.tmp/` and what it holds. `scadactl config stage` runs as root and reads the
  operator's tree with the rules of stage 1: it opens each entry with
  `O_NOFOLLOW` and refuses a symbolic link, a regular file with more than
  one link (`st_nlink` above 1, a hard link: CF-101 `{path} has more than
  one link`), and any file that is not a regular file or a directory,
  before it copies a byte, so that no link in a tree can make root copy a
  file the operator could not read. Any error of stage 1 refuses the whole
  tree, and nothing is copied.
- **A changed uid.** A reinstall can change a uid without a commit.
  `scada-conf --observe` (section 13, step 3) looks up, for every process
  of the active `tag-set.json`, the uid of its user now, with the checks of
  section 12.2; a missing user, uid 0 or a uid shared with another process
  counts as changed. If any differs from the uid the tag set holds, it
  validates the active tree again (stages 1 to 7) and commits it as a new
  version (author root, uid 0; origin `uid`; comment "service uid changed";
  the old and new uids logged), observes its apply (13.5) and records the
  result. Since the uids are the only input of `config_hash` that comes from
  the unit (12.8; group ids are not an input), this finds exactly what
  building the tag set again would find, at the cost of a lookup; a test
  compares the two. The commit passes an explicit flag that lets a tree
  equal to the active one be committed; a manual commit of the active tree
  stays refused ("nothing to commit"). If the validation or a check
  refuses the tree, nothing is committed, `active` stays as it is, the
  report is logged at ERROR and `--observe` exits 4 (section 13); the
  services are not held, and a service whose uid changed waits, as above.
  The old version is not changed. A commit made gives a NOTICE with its own
  `MESSAGE_ID` (listed in `services/scada-conf/README.md`).
- **`rechecked.tmp/`**, a copy of a stored tree that an automatic commit or
  a rollback validates (ruled by the lead on #102, 2026-12-03; the rollback
  in 0.18). The validation child runs as `scada-check`, which may not read
  `versions/<n>/tree`, so `--observe` copies the active tree, and
  `scadactl config rollback` the tree of the version it restores, into
  `rechecked.tmp/`, and each validates and commits from the copy. It is
  a copy, never a link: read from `versions/<n>/tree` opened by descriptor
  under the store lock, and written with the rules of `stage` (symbolic
  links, hard links and special files refused, the size and count bounds of
  stage 1) and the modes of `staging.tmp/`: directories 2750 and files 0640,
  root, group `scada-check`, each set with `fchown` before a byte is
  written. Nothing in `versions/` changes mode or group. It is made,
  validated and removed under the store lock, removed as soon as its copy
  is in `<n>.tmp` and before `active` moves, the store's root `fsync`ed
  between the removal and the rename of `active`, so that one left by a
  cut means `active` has not moved (0.18); `--recover`, and every
  command that runs recovery under the lock, removes one it finds, as it
  removes `staging.tmp/`, and a leftover copy is never used. `staging/` and
  `staging.tmp/` are never touched, so an operator's staged edits survive.
  This gives the child nothing it could not read before: every stored tree
  was read by `scada-check` at its own commit, as a staged tree, as such a
  copy, or as the first-start tree every user may read (13.5).
- **One command at a time.** `scadactl config` and both `scada-conf`
  oneshots take an exclusive lock (`flock`) on `lock` before they read or
  write the store, and hold it from staging to the end of the observation
  of the apply. `lock` is mode 0600, root's, so that no service can take
  the lock and block a commit; it is opened close-on-exec, so a child
  (13.1) never holds it. A `flock` is released by the kernel when its
  holder ends, however it ends, so the lock never goes stale. Another
  command waits for the lock at most 60 s by default and then fails with a
  message that names the holder's command; it never interleaves. The holder writes its command
  and pid into `lock` for that message; they are information only, and
  the `flock` alone decides who holds the store.

`/run/scada` is made at every boot by the tmpfiles line
`d /run/scada 0755 root root -` (`deploy/tmpfiles.d/scada.conf`); it holds
the host lock of 13.1.

Ownership and modes: everything under `/var/lib/scada/conf/` belongs to
root, group `scada`; directories `2750`, files `0640`; the group never
writes. Two entries differ: `lock` is root's alone (`0600`), and
`staging/`, `staging.tmp/`, `rechecked.tmp/` and what they hold have group `scada-check` (above), and so
does `check/`, whose files are root's, mode 0400, each only while its
check runs (13.1). The package creates the root of the store with the tmpfiles line
`d /var/lib/scada/conf 2750 root scada -`. Nothing is readable by other
users: the tree holds the network layout of the site. Every service is in
group `scada` and reads; only root, through `scadactl config` and the
`scada-conf` oneshots, writes (section 15.1).

### 13.3 The expanded file

`expanded/<process>.json` is the interface between `scada-conf` (#102) and
the drivers and `scada-io` (#104, #107). It is written and read by one
library type of `libscada-conf`, `ExpandedConfig`, and by nothing else.

- **Absent file.** `scada-conf` writes no expanded file for a process that
  is not in the tag set (a protocol with no channel). The absence of
  `expanded/<process>.json` in the version is what "no channel" means to
  the driver (13.7).
- **Content.** `format: "scada-expanded"`, `format_version: 1`, the
  `writer` (the `scada-conf` build that wrote it), `process`, `config_id`,
  `config_hash`, the names of the secrets the process may read, and its
  expanded channels, devices, points and outputs, and the tables of
  `enums.yaml` they name (below), each node with the
  configuration's file index, line and column and the device instance it
  belongs to (a table of the tree's file names and one of the instances
  head the file), so that a driver reports a diagnostic against the file
  the user wrote, at the place validation would (driver interface contract
  4). Each output's fail-safe actions, resolved from its keys or their
  defaults (section 7.4, ruling O-12), stand in a table beside the outputs,
  one entry per output with its name, its four actions, the `after` of its
  control-loss action, its `failsafe_retry` and `failsafe_max_refusals`,
  and the latch's `latch_after`, `latch_window` and `latch_clear_after`
  (D-401), so that a driver defaults none of them itself (D-192). The
  latch's three fields are required in format 1 from 0.69, as `authority`
  is from 0.11, and the loader gives none of them a default: an entry
  without one is refused by the key's name, and one without the latch's
  fields also with the remedy, to commit the tree again right after the
  upgrade.
- **Process settings.** A driver loads only its own expanded file, so the
  settings of `system.yaml` that a process acts on are in it, resolved:
  `process_settings` holds `data_plane.generation_change_limit`, the
  process's `data_plane.processes.<process>.control_attach_grace`,
  `realtime.cpus` and, for `io`, `realtime.io_priority`, each with its
  default when the tree does not give it, as text like every other value.
  The key is `process_settings` because `process` already names the
  process. Its values are in the ranges of section 3, and `io_priority` is
  in the file of `io` and of no other process. Only a real-time thread uses
  `realtime.cpus` (section 3): a process without one, every protocol driver
  in phase 2, carries the list and ignores it, and sets no CPU affinity.
  CPU numbers go up to 4095, so a process that uses them sizes its CPU set
  for them (`CPU_ALLOC`), not with the fixed set of 1,024 CPUs. The loader
  gives each value read as well as its text (durations in nanoseconds, CPU
  and priority numbers), so that no reader parses the text itself.
- **Scan period** (D-317; the product owner's rulings on #107: option A,
  and the cap at 100 ms).
  The `process_settings` of `io`, and of no other process, also hold
  `scan_period`, the period of `scada-io`'s scan (driver interface
  contract 13.1):
  - it is min(the shortest `tasks.<name>.period` of section 9.1 over
    every task of the tree, 100 ms): the three default tasks count when
    the tree has no `control/tasks.yaml`, and a task with no program or
    with `rt_required` counts like any other. When several tasks have the
    shortest period, it is that period, capped. When the tree has no task
    (a `tasks.yaml` whose `tasks` is empty), it is 10 ms. A task slower
    than 100 ms runs less often than the scan;
  - it is a duration of section 2.2 in whole milliseconds, 10 ms to
    100 ms. Being computed, it is stored in the canonical text `<n>ms`
    (`10ms`, `50ms`, `100ms`), whatever unit the task was written in, and
    the loader gives it in nanoseconds;
  - the loader accepts only that canonical form: one or more ASCII digits,
    the first not `0`, then `ms` (`[1-9][0-9]*ms`). No sign, no leading
    zero, no white space and no other unit. Digits that do not fit 64 bits,
    or a value whose nanoseconds do not fit a signed 64-bit integer, are
    out of range and refused, never wrapped;
  - no other key and no command-line option sets it;
  - the loader refuses, as a file outside the encoding (below): an `io`
    file without `scan_period`; one whose `scan_period` is not in that
    form or is outside 10 ms to 100 ms; and the file of any other process
    that has the key. What a refusal does depends on when it comes, as for
    every refused file (driver interface contract 10, 12), and the process
    never exits for it:
    - **at a start**, `scada-io` runs no channel, requests no line, and
      reports `config_state` 2; `scada-conf` reports the apply `failed`
      (13.6);
    - **at a reload**, the refusal comes at the load, before anything of
      the running configuration is touched. The running configuration
      stays in force: its scan goes on at its period, its lines stay
      requested and driven, and nothing is released. `scada-io` reports
      `config_state` 2 for the refused version and logs the refusal at
      ERROR (driver interface contract 12, conformance test 31);
  - a change of the shortest period alone keeps `config_hash` (12.1), so
    it reaches `scada-io` as a reload, and `scada-io` re-times its scan
    live at a cycle boundary: no channel ends and no line moves (driver
    interface contract 12, 13.1).
- **Authority.** `authority` is a table beside the outputs, as the
  fail-safe table is: one entry per output, in the order of `outputs`, with
  the output's name, its area, the area's `local_blocks_auto` (`true` or
  `false`, its default applied), the area's `local_panel.input` and
  `active`, or both empty when the area has no panel (section 7.1), and
  where the area is named in areas.yaml, so that a driver places a refusal
  on the area as validation would. An entry that blocks AUTO has a panel
  (CF-718). The driver framework's check 6 reads
  it (driver interface contract 8.2).
- **Sources.** `sources` lists the sources of the process's command queues
  in the order of section 12.3: `cmd` first when the process has a
  `cmd.<protocol>.cmd` queue, then `T(task)` of each task with a queue to
  it, in increasing byte order, each once. An empty list means no command
  queue: the process runs no command thread.
- **Enumerations.** The file is self-contained for enumerations: a point's
  `enum` is a table inline, or the name of a table in its device's `enums`
  or in the file's own `enums`. The root map has, after `outputs`, one key
  `enums` when a point of the process names a table of `enums.yaml` that
  its device's own `enums` lacks: each such table once, in byte order of
  name, as written in `enums.yaml`; a table no point names is left out, and
  a file whose points name none has no `enums` key. Devices keep their own
  `enums` as written and get no copies. A point's name resolves in its
  device's `enums` first, then in the file's (the order of section 5.5,
  which looks in the template before `enums.yaml`). The loader refuses a
  file in which a point names a table found in neither, an `enums` that is
  not a map of at least one table, and a table that is not a map. The
  tables come from `enums.yaml`, a file of the tree, so a file stays within
  the node bound of a tree that section 1.3 accepts.
- **Required parts.** `process_settings`, `authority` and `sources` are part
  of format 1 and required: the loader refuses a file without one of them,
  or with one outside its form, as a file outside the encoding, and the
  writer writes each of them always, every value resolved. The writer and
  the loader merged with #222 (slice 102a of #102) had none of them; that
  loader was used by tests only, and no driver read format 1 before 0.11.
  Slice 102c of #102 adds them to both, before a driver reads the file
  (#104, #107).
- **Values keep their written form.** Every scalar is stored as its source
  text with its resolved type (section 1.2): `10` and `10.0`, `0x7FFF`, a
  64-bit pattern and a decimal are kept as written, so that the loader
  types them exactly as stage 2 did. Nothing is stored as a JSON number. A
  value computed by a configuration expression has no source text: it is
  stored in a canonical text (an integer in decimal; a real as the shortest
  decimal that reads back to the same binary64; a string as it is) with
  its type and the location of the expression.
- **Limits.** An expanded file has its own limits, checked by the loader
  before the work they bound: 64 MiB, 8,000,000 nodes, nesting depth 32,
  and the scalar and key limits of section 1.3. They are sized for
  `limits.max_tags` (50,000 by default) in one process at about 40 nodes
  per point: 2,000,000 nodes; the #108 composition gives about 30,000
  points. `scada-conf` checks the same limits on the file it writes, so a
  tree whose expanded file for one process would pass them is refused at
  validation (CF-1016, stage 7), never by the driver's loader. A file that
  breaks a limit or fails to parse is refused as a whole; the driver runs
  none of it (13.5).
- **JSON subset.** UTF-8 without a byte order mark; objects, arrays and
  strings only (no numbers, `true`, `false` or `null`, except
  `config_hash: null` offline); no duplicate key in an object; the escapes
  of RFC 8259 and no others. The loader refuses anything else.
- **Format version.** The loader reads its own `format_version` and the
  one before it. An update that changes the version makes `scada-conf
  --observe`, at boot (section 13, step 3), commit a new version of the
  active tree with the new files when `meta.json`'s `expanded_format` is not
  this build's (author root, uid 0; origin `format`; comment "expanded
  format changed"), as for a changed uid (13.2), with its flag, its refusal
  and its exit status 4; until then drivers read the old files. When both
  a uid and the format changed, one commit is made, origin `uid`, with both
  comments.
- **Load time.** A driver loads and compiles the file on a thread of its
  own, never on the thread that writes the heartbeat (driver interface
  contract, process start), so that a large file delays the report, not the
  heartbeat; the 2 s of reference 15.2 is a target for the #108 composition,
  and a larger file is reported `late`, not lost.
- **Round trip.** Conformance test 21: for every tree of the corpus, the
  compiled configuration of each process from the tree in memory equals,
  field for field, the one compiled from the file written and read back. The
  loader is a fuzz target (section 14).

### 13.4 Commit

1. `scada-conf` validates the staged tree (stages 1 to 7, with stage 7 as in
   13.1) and writes the new version into `versions/<n>.tmp/`: each file is
   written, `fsync`ed and closed, then each directory is `fsync`ed, deepest
   first.
2. It renames `versions/<n>.tmp` to `versions/<n>` and `fsync`s `versions/`.
3. It writes `apply.json.tmp` (version `n`, the previous version, the kind
   of apply, the processes not installed (13.6), state `started`, the start
   time), `fsync`s it, renames it to `apply.json` and `fsync`s
   `/var/lib/scada/conf/`. Only then does it create a symbolic link
   `active.tmp` to `versions/<n>`, rename it over `active` (an atomic switch)
   and `fsync` `/var/lib/scada/conf/` again. POSIX does not order two
   renames, and on some file systems (F2FS, UBIFS) the second can reach the
   disk before the first; the `fsync` between them makes `apply.json` reach
   it first, so that a link that names the new version is never found
   without its `apply.json`. From the rename of `active` on, the new version
   is the active one, also after a power cut.

`apply.json` alone does not say that a version became active; the link
does. At boot `scada-conf --recover` compares the two: if `apply.json` says
`started` for a version that `active` does not name, the power cut came
inside step 3 before the rename; the apply is recorded as `not applied`,
and the version, never active, is removed (by way of `<n>.del`, 13.2).
Start-time recovery decides from the state in `apply.json`, from the
history and from the names `<n>.tmp`, `*.del` and `*.tmp`, which it
removes; it never decides from a version being newer than the one `active`
names, since a refused version (13.5) is newer and stays. Commits run one
at a time and step 3 writes `apply.json` first, so a version `<n>` that is
not named by `active` and is higher than the version `apply.json` names
never reached step 3: a power cut came after step 2, before or after its
`started` history entry. `--recover` removes it by way of `<n>.del`, and
writes its result `not applied` if the history holds its `started` entry;
with no `started` entry the commit was never reported, and only the log
records the removal. `--recover` deletes a version only on that reading:
an `apply.json` it cannot read, or that is damaged, stops it with an error
and it deletes nothing. A missing `apply.json` counts as "no apply yet",
and every version not named by `active` as never applied, only when the
history holds no result entry either; a missing `apply.json` beside a
history with a result entry stops `--recover` with an error, deleting
nothing.

The kind of apply is decided at commit against the generation that is
running, and told to the user before they confirm (reference 12.4 step 5):

- **reload**: the new tag set's `config_hash` equals the `config_hash` in
  the header of the current generation (tag database contract 5);
- **restart**: it differs, and the data plane changes generation (reference
  5.5). Comparing with the running generation, not with the stored hash of
  the active version, also covers an active version whose generation was
  never built (a hung `scada-tagd`, below).

Between steps 2 and 3 the `started` entry of the history is written
(13.2); if it cannot be, the commit is refused with nothing moved.

Only one apply runs at a time, and only one command works on the store at
a time (the lock, 13.2). A command that takes the lock and finds
`apply.json` `started`, `reverting` or `reverting_at_boot` finds an apply
whose holder is gone, since the holder held the lock until its result: it
finishes that record first (it completes a switch back, or observes the
reports again for 30 s as R3 or G5 and records the result, 13.5), and only
then goes on with its own work. `switched_back` is final, like a result. A commit is refused with `APPLY_IN_PROGRESS` (not a CF code: it
is not about the tree) only while another command holds the lock, after
the bounded wait.

### 13.5 The apply, step by step

Every service, `scada-tagd` included, watches `/var/lib/scada/conf/` for the
rename of `active` (an inotify watch on the directory) and also reads the
link every 5 s, so that a missed event delays an apply but cannot lose it.
Each service remembers the version number the link named when it last
handled a change, and acts only when the link names another one, so the 5 s
look does not repeat an apply.
`scada-conf` signals no process: the link is the only trigger, and no
helper takes part (ruling O-13; reference 5.5 speaks of a reload signal). A service
opens the version directory the link names once and reads `meta.json` and
its expanded file from it, so that a second switch between two reads cannot
mix versions. `scada-tagd` reads its tag set, `<store>/active/tag-set.json`
(`/var/lib/scada/conf/active/tag-set.json`), the same way: through the
directory of the version `active` names, opened once, not by the path. Its
unit passes it the store directory (`--store`), not `--tag-set`; a tag set
path given by hand is for hand use and tests and follows no store (D-227).
It is not the `/etc/scada/tag-set.json` of D-27.

**The pair `config_id` and `config_state`** (#289). A process reports
through two tags, written and read one after the other, so a reader
between two writes could pair one configuration's `config_id` with
another's state: a false "applied" for a refused configuration, or a
restart's state 0 taken as a refusal. No order of two writes closes that
for a reader of one pass, so the writer and the reader keep these rules.

- **Writer** (every process, for its own two tags; `scada-tagd` for
  `sys.proc.tagd.*`): when `config_id` changes, it writes `config_id` 0,
  then `config_state`, then the new `config_id`. A change of
  `config_state` alone, for the `config_id` already written, writes
  `config_state` alone. A `config_id` never written yet (NOT_INIT) may go
  without the 0; a writer that cannot tell what its `config_id` holds
  writes the 0. `config_id` 0 is never a report. If a write of a change
  fails, the change ends there and the next change writes the pair again
  from the 0. So every state of a new `config_id` is written after a 0
  that replaced the old one.
- **Reader** (`scada-conf`, at R3 and G5 and wherever it reads a
  report): it reads `config_id`, then `config_state`, then `config_id`
  again (tag database contract 11.4, as an observer). It counts the pair
  only when both reads of `config_id` give the same non-zero value with
  the same `change_count` (the count also rejects an id that moved away
  and back between the reads). When neither read gives an id (no GOOD
  value, or 0), the state is the process's last state with no
  `config_id`: it is never paired with any `config_id`. Anything else is
  torn and is read again, at most 3 passes in one look; after the third,
  the look has no reading ("not yet"), never a guess.

**Reload** (same `config_hash`):

| Step | Who | What |
| --- | --- | --- |
| R1 | Every service in the tag set | Sees the change, reads `active/meta.json` and its own `active/expanded/<process>.json`, checks that both carry the same `config_id` and that the file's `config_hash` equals the generation's, and reports the new `config_id` with `config_state` 0 by the writer rule above |
| R2 | The same | Applies the new configuration as a whole or not at all (driver interface contract 12): the new compiled configuration is built aside and swapped in one step, and writes `config_state` 1 for the new `config_id` by the writer rule above (the state alone, the id already written at R1); a refusal leaves the running configuration in force, and the process writes `config_state` 2 with a log record. Which changes take effect without a restart of a channel or device is DI 12's table |
| R3 | `scada-conf` | Observes the tags (tag database contract 11.4; it does not attach) until every process in the tag set reports state 1 or 2 together with the new `config_id`, read by the reader rule above, or 30 s have passed; then reports (13.6). A `config_state` read next to another `config_id` is a report of an earlier apply and is ignored, so a stale state 2 is never taken for this one |

**Restart** (another `config_hash`):

| Step | Who | What |
| --- | --- | --- |
| G1 | Every service but `scada-tagd` | Sees the change, finds that `active/meta.json` carries another `config_hash` than its generation, writes `config_state` 3 (waiting for the generation change; `config_id` stays the old one) and **keeps running unchanged** on the old generation with the configuration it has: polling, commands and outputs go on. It reads no new expanded file yet |
| G2 | `scada-tagd` | Sees the change, reads `active/tag-set.json`, checks that its `config_hash` equals the one in `meta.json` and that it builds (tag database contract 14), and runs the generation change of tag database contract 11.3: it builds the new generation, switches `current`, and sets the old header RETIRING. If the tag set does not build, `scada-tagd` keeps the old generation, logs why, and writes `sys.proc.tagd.config_state` 2 |
| G3 | Every service in the old generation | Sees RETIRING at its next heartbeat and applies `on_generation_change` (section 7.4) to its outputs. Drains and detaches as tag database contract 11.3 step 2 and the driver interface contract (generation change) say |
| G4 | Every service in the new tag set | Attaches to `current`, loads the expanded file of that generation (below), checks its `config_hash` against the new header, resolves, writes `config_id` and `config_state` 1 and resumes. A service that is not in the new tag set (a protocol whose last channel was removed) detaches and idles (13.7) |
| G5 | `scada-conf` | Observes the new generation until every process of it reports state 1 or 2 together with the new `config_id`, or 30 s have passed; then reports (13.6). Whether the apply took longer than `data_plane.generation_change_limit` (default 5 s, reference 5.5) decides `applied` or `late` |
| G6 | Every output writer | For an output that exists in both versions: if the writer is not running in the new generation when the limit has passed since it saw RETIRING, its outputs with `hold` go to their safe state (reference 5.5, section 7.4); the writer measures this itself, because `scada-conf` writes no output. Outputs that the commit removes are handled at G3 (below) |

- **When the 30 s start.** For the command that commits, the 30 s of R3
  and G5 start at the rename of `active`. For `--observe` after a boot,
  they start once `scada-tagd` has reported ready: after its wait for the
  clock (tag database contract 1.2), and after it has built a generation
  or written its refusal record (below), so that a slow build is not taken
  for `incomplete`. Since 0.28 `scada-tagd` also reports ready while it
  waits for a usable version (below): with no `active` there is no apply
  `started` to observe (`--recover` always leaves `active`), and with a
  store or tag set it cannot read it writes no refusal record, so the 30 s
  pass and `--observe` records `incomplete`, not `failed`. A result, once
  written to `apply.json` and the history, is final: a later report does
  not change it.
- **`scada-tagd`'s wait for a usable version** (0.28; ruled by the
  committee for #452, D-321). With no `active`, or with a store whose
  `active` or version cannot be read (a damaged link or `meta.json`), or a
  `tag-set.json` that cannot be read (an I/O or permission error, or not a
  regular file; no refusal, so no record is written), `scada-tagd` reports
  readiness with the reason as its status (`STATUS=`) and waits
  in-process, looking at the store on each change and every 5 s, so that
  its unit's start limit (reference 14.4: 5 failed starts in 10 min) is
  never reached by a wait. It recovers by itself once the store or tag set
  can be read. The first failure is logged once; while the wait keeps
  failing, `scada-tagd` logs `the wait for a usable version keeps failing`
  (WARNING, `MESSAGE_ID` `99d2384f23364e82ae6d33159def3a0e`, with REASON,
  COUNT, the failed looks so far, and FIRST_TIME_US, the wall time of the
  first failure in microseconds since the epoch) 10 min after the first
  failure and every 10 min after it was last logged; and, when the wait
  stops failing after such a WARNING, `the wait for a usable version no
  longer fails` (NOTICE, `MESSAGE_ID` `7df8c54b3af3485d9c8cbcea748ebb35`,
  with OUTCOME `built`, `refused` or `no_active`, COUNT and FIRST_TIME_US).
  Readiness does not mean a generation exists: the services wait for one
  themselves.
- **The expanded file of a generation.** A service loads the expanded file
  whose `config_hash` equals the header of the generation it attaches to: the
  one in `active` if it matches, else that of the newest version not newer
  than `active` whose `meta.json` carries that `config_hash`. So a service
  that starts or restarts between G1 and G2 (the old generation is still
  `current`) runs the old configuration on the old generation, and moves at
  G3 with the others. A mismatch never stops polling while a matching
  version exists.
- **No matching version.** Only if no version carries the generation's
  `config_hash` (a version store damaged by hand) does the service run none
  of its channels, write `config_state` 2, log why, and wait for the next
  change of `active` or `current`.
- **G2 refused.** `scada-conf` sees `sys.proc.tagd.config_state` 2 and
  switches `active` back to the previous version (the refused one never
  ran; this switch is not a new version), in the order of commit step 3:
  it writes `apply.json.tmp` with state `reverting` and the version it
  goes back to, `fsync`s it, renames it to `apply.json`, `fsync`s
  `/var/lib/scada/conf/`, and only then renames a new `active.tmp` over
  `active` and `fsync`s the directory again. It then records the result
  (`failed`) in `apply.json` and the history and reports the apply failed.
  The refused version stays on disk, as any version the history names.
  The services saw no RETIRING and never left the old configuration. Each
  sees the switch back as a change of `active` to the version it runs (the
  same `config_hash` as its generation and the same `config_id` it runs):
  it writes `config_state` 1 again and does nothing else; `scada-tagd`
  writes its own state back to 1. A tag
  set that `scada-conf` validated fails to build only on a fault of the
  unit (shared memory too small, tag database contract 3.4), so this is
  rare and is reported as a fault.
- **G2 refused with no generation** (ruled by the lead on #223; tag
  database contract 1.2 is unchanged). When `scada-tagd` refuses the tag
  set of `active` at its start and has no generation to keep (after a boot,
  `/dev/shm` is empty), there is no `sys.proc.tagd.config_state` to read, so
  it records the refusal in a file instead: `/run/scada/tagd/refused.json`,
  in a directory only `scada-tagd` writes, created by the tmpfiles line
  `d /run/scada/tagd 0750 scada-tagd scada -` (`/run/scada` itself stays
  root's). The file is written by a temporary file and a rename, mode 0640,
  at most 4 KiB, in the JSON subset of 13.3: `format`
  (`scada-tagd-refused`), `format_version` (`1`), `config_hash` (the
  refused tag set's), `boot_id` (the contents of
  `/proc/sys/kernel/random/boot_id`), `time_ms` and `reason` (free text, at
  most 1,024 bytes). `scada-tagd` keeps running without a generation and
  feeds its watchdog, in the same way as it waits for the first `active`
  (13.5; D-164 leaves that wait to #102, which builds both), and removes
  the file once it builds a generation.
  `scada-tagd` removes the record before it starts any build, so a record
  never outlives the refusal it reports. `--observe`, and a command that
  takes the lock and finds the apply `started` (13.4), open it with
  `O_NOFOLLOW` and `O_NONBLOCK` (a FIFO in its place cannot hang the
  reader) and take it as a refusal only if, checked through the opened
  descriptor (`fstat`), it is a regular file owned by `scada-tagd` with
  mode 0640, it reads whole and strictly within its bound, its `config_hash` equals that of
  `active`, and its `boot_id` is this boot's (`/run` is a memory-backed file
  system, so a file of an earlier boot cannot normally be there; the field
  makes that a check rather than an assumption). Anything else counts as no
  file and is logged: a malformed, stale or foreign file never causes a
  switch back. With a valid record, and after checking again that no
  generation exists, the reader switches `active` back as for a refused G2
  and records `failed`; with no record and no generation
  after 30 s, it records `incomplete`, as for a hung `scada-tagd` (below).
- **A switch back at boot** (ruled by the product owner on #102,
  2026-12-02; order and records ruled by the lead, 2026-12-03). The rule
  above acts only while the apply is `started`. A version whose result is
  already final (an `incomplete` after a hung `scada-tagd`, or a refusal
  that `scada-tagd` reported before the observer's first read) can still be
  refused by `scada-tagd` at the next boot, leaving the unit with no data
  plane. So `--observe`, at its step 2 in each boot (section 13), takes a
  valid refusal record for the tag set of `active`, with every check of the
  bullet above, as a refusal **whatever state `apply.json` holds**, and
  switches `active` back:
  - **The target** is the newest version other than the refused one whose
    result was `applied` or `late` (the last known good, which the history
    records) and that no `switch_back` entry names as refused: **a version
    refused at boot is never a target again** (ruled by the product owner,
    2026-12-03, 0.17). No later result can make it one: a version has one
    result entry, written at its first apply (13.2), a switch back records
    no result for its target, and a rollback is a new version. The target
    must still exist under `versions/`. At each commit, retention keeps the
    target of the version then active (13.2), so at the first switch back
    after a commit there is no target only when no version that may be one
    was ever `applied` or `late`. In a cascade, retention has not run since
    that commit, so an older target may be gone, and that too is no target.
    Then `active` stays,
    nothing is written, an ERROR with its `MESSAGE_ID` names the refused
    version, and `--observe` exits 3 (not restarted). There is no stand-in
    target (ruled by the product owner, 2026-12-03): until `scada-tagd`
    reports its state (#102's slice 102g), no version is `applied` or
    `late` and the rule has no target, so the boot oneshots and 102g reach
    a unit together.
  - **Once per boot.** The `switch_back` history entry (13.2) carries the
    `boot_id`; `--observe` does nothing at step 2 when the history holds
    any `switch_back` entry with this boot's `boot_id`, whichever version
    it names, so a restarted `--observe` never switches twice in one boot,
    and a target refused in the same boot waits for the next one.
  - **Checks first.** Under the store lock and before step 1, `--observe`
    checks that no generation exists (with the tag library's own reader)
    and that the target exists under `versions/`. If a check fails,
    nothing is written: a generation means no switch back, and a missing
    target is no target (`--observe` exits 3, as above). The target cannot
    vanish after the check, since retention also runs under the lock.
    Once step 1 is written the decision is journalled, and steps 2 to 4
    complete, as a finisher's do, unless the history append fails (below).
  - **Order**, each write `fsync`ed with its directory before the next:
    1. `apply.json` (by `apply.json.tmp` and a rename) in state
       `reverting_at_boot`, naming the refused version and the target;
    2. the `switch_back` history entry;
    3. a new `active.tmp` renamed over `active`;
    4. `apply.json` in state `switched_back`, naming both versions.

    The refused version's result entry is not changed: a result is final.
    If the history append (2) fails, nothing moves ("no audit, no action";
    ruled by the product owner, 2026-12-03): `apply.json` is written back
    to what it held before step 1, the failure is logged at ERROR with its
    `MESSAGE_ID`, and `--observe` exits 5 (not restarted). The unit stays
    on the refused version until an operator fixes the cause. If writing
    `apply.json` back fails too, the `reverting_at_boot` it holds is
    finished by the next holder of the lock (below), which appends the entry
    before it moves `active`.
  - **Who finishes it.** An `apply.json` left `reverting_at_boot` is
    finished by whoever next takes the lock: the restarted `--observe` in
    the same boot, `--recover` at the next boot (before `scada-tagd` reads
    `active`), or a command (13.4). It appends the `switch_back` entry if
    the history has none for that version and `boot_id`, renames `active`
    if it does not name the target, and writes `switched_back`. The
    `boot_id` is the one `reverting_at_boot` records, that of the boot in
    which `scada-tagd` refused, never the finisher's own. The finisher does
    not look for a generation again: the decision was journalled when
    `reverting_at_boot` was written, and a later generation of the refused
    version does not undo it. A finisher whose own append fails moves
    nothing and leaves `reverting_at_boot` as it is: `--observe` exits 5,
    `--recover` exits 1, and a command fails, each logged.
  - **A cascade.** If the target is refused too, it waits for the next
    boot, whose `--observe` switches back again by the same rule: to the
    newest `applied` or `late` version that no `switch_back` entry names as
    refused, the version refused then included. A cascade therefore never
    goes back to a version refused before, and cannot alternate between two
    versions: each boot of refusals takes it to an older version, until
    none is left. One switch back happens per boot, so a chain of refused
    versions is undone one boot at a time; retention keeps only the target
    of the active version for certain (13.2), so an older one may be gone,
    and then there is no target.
  - `scada-tagd` then builds from the target, and every service sees a
    change of `active` (13.5). The refused version stays on disk.
- **Removed outputs.** An output whose channel, device or own entry the
  commit removes has no writer in the new generation. At G3 its writer
  applies the output's old `on_shutdown` to it, as at an orderly stop of
  the writer, and then never writes it again; with `hold` the device keeps
  the output as it is. G6 does not apply to it.
- **A slow writer.** A writer that needs longer than the limit to drain,
  detach and attach (a long write deadline, 9.2 of the driver interface
  contract) sends every `hold` output it writes to its safe state on every
  tag-set change. This is the consequence of reference 5.5 and is put to
  the product owner with G6 (O-18).
- **`scada-tagd` hangs** (no new generation, no state 2, so no RETIRING is
  ever seen): nothing goes safe, because control is not lost: every service
  keeps running on the old generation with the old configuration, and
  stays in `config_state` 3. After 30 s `scada-conf` reports `incomplete`
  and does not switch `active` back: an accepted commit then stays
  unapplied, and the old configuration in force, until `scada-tagd`
  restarts (ruling O-19).
  The apply completes when `scada-tagd` recovers: a restart by its watchdog
  computes the tag set of `active` (tag database contract 11.1) and runs G2.
- **G6 is fail-safe behaviour** and needs review by a person: an output
  writer that saw RETIRING and is not running in the new generation within
  the limit sends its `hold` outputs to their safe state, whether or not
  `scada-tagd`, `scada-conf` or the others are still working (ruling O-18).
- A process that `scada-tagd` reports as not leaving the old generation
  (tag database contract 11.3 step 3, 30 s) is named in the report.

**Power cut or crash at each point.**

| When | What the next start finds | Who | What happens |
| --- | --- | --- | --- |
| Inside commit step 1 | `active` on the old version; a `<n>.tmp` | `--recover` | Removes it; nothing was reported, and the history has no entry for `<n>` |
| After commit step 2, before the rename of `apply.json` (with or without the `started` history entry) | `active` on the old version; a version `<n>` higher than the one `apply.json` names, not named by `active` | `--recover` | Removes it by way of `<n>.del` (13.4); writes its result `not applied` if the history holds its `started` entry, and only logs the removal if not |
| Inside commit step 3, after the rename of `apply.json` and before that of `active` | `active` on the old version; `apply.json` `started` for a version `<n>` that `active` does not name | `--recover` | Removes `<n>` by way of `<n>.del` and records `not applied`, in `apply.json` and as the result entry of `<n>` |
| After the rename of commit step 3, any later step | `active` on the new version; `/dev/shm` empty after a boot | services, `--observe` | `scada-tagd` builds the first generation from `active` (tag database contract 11.1); every service attaches with the new expanded file. `--observe` finds `apply.json` `started`, waits for the reports as in R3 or G5, and records the result with "after restart" |
| `scada-tagd` restarts between G1 and G2 | `current` on the old generation, another `config_hash` in `active` | `scada-tagd` | At its start it computes the tag set of `active` (11.1 step 1), cannot reuse `current`, and builds the new generation as in G2 |
| A driver restarts between G1 and G2 | `current` on the old generation | the driver | It loads the old version's expanded file (above) and moves at G3 |
| A driver restarts after G2 | `current` on the new generation | the driver | It attaches there with the new file; G4 |
| The committing command is killed during R3 or G5 | `apply.json` `started`, the lock free | the next command, or `--observe` at boot | The next command that takes the lock waits again for the reports, from the time it starts, records the result, then does its own work (13.4) |
| A power cut after `scada-tagd` refused G2 and before the switch back | `active` on a version whose tag set does not build; `apply.json` `started`; no generation after the boot | `scada-tagd`, `--observe` | `scada-tagd` refuses the tag set at its start, has no generation to keep, and writes its refusal record (below); `--observe` sees `apply.json` `started` and a valid record for `active`, switches `active` back as above and records `failed`; `scada-tagd` then builds from the old version |
| A power cut during the switch back | `apply.json` `reverting`, `active` on either version | `--recover` | Completes the switch back to the version `apply.json` names (renaming `active` again if it does not name it yet) and records `failed`, before `scada-tagd` reads `active` |
| A switch back at boot, before `reverting_at_boot` reaches the disk | `apply.json` as it was; `active` on the refused version; no `switch_back` entry | `--observe` restarted, or at the next boot | Nothing was decided: the next `--observe` reads the refusal record again and decides afresh |
| A switch back at boot whose `switch_back` entry failed, while `apply.json` is written back | `apply.json` `reverting_at_boot` or as it was; `active` on the refused version; no `switch_back` entry | `--observe` restarted, or `--recover` at the next boot | If `apply.json` was written back, as the row above. If it still holds `reverting_at_boot`, the finisher appends the entry and moves `active`, as the next row |
| A switch back at boot, after `reverting_at_boot` is written, before the `switch_back` entry | `apply.json` `reverting_at_boot`; `active` on the refused version; no `switch_back` entry | `--observe` restarted, or `--recover` at the next boot | Appends the `switch_back` entry, renames `active` to the target and writes `switched_back` |
| The same, after the `switch_back` entry, before the rename of `active` | `apply.json` `reverting_at_boot`; `active` on the refused version; the entry written | the same | Writes no second entry; renames `active` to the target and writes `switched_back` |
| The same, after the rename, before `switched_back` | `apply.json` `reverting_at_boot`; `active` on the target; the entry written | the same | Writes `switched_back` only |
| An automatic commit or a rollback, with `rechecked.tmp/` present (13.2; it is removed before `active` moves) | `active` on the version it was; `rechecked.tmp/`, whole or not; perhaps a `<n>.tmp` | `--recover`, or the next config command | Removes `rechecked.tmp/` and `<n>.tmp`; nothing was committed: the next `--observe` makes an automatic commit again, and a rollback is made only if the operator runs it again |
| First start of a unit | No version and no `active` | `--recover`, then `--observe` | The package installs a minimal tree (`system.yaml` only, #105) in `/usr/share/scada/initial-tree/` (under the install prefix; the package never writes the store); `--recover` reads it with the rules of stage 1, validates it through stage 7 and commits it as version 1 (origin `initial`, author root, comment "first start"); `--observe` records its result; until `active` exists `scada-tagd` and the services wait for it (`scada-tagd` reports ready meanwhile, below). A tree that does not validate is not committed, and `--recover` logs the report and exits 1 |

### 13.6 What the apply reports

The result is written to `apply.json` and the history (13.2), logged, and
returned to the command that committed if it still waits:

| Result | When |
| --- | --- |
| `applied` | Every process of the (new) tag set reported the new `config_id` with state 1 within the limit (2 s reload, 5 s restart) |
| `late` | The same, after the limit; the time taken is given |
| `failed` | A process reported state 2 (its log record is attached), or G2 was refused (the link went back, 13.5); the operator decides whether to roll back by a new commit |
| `not applied` | A power cut inside commit step 3 before the rename (13.4): the version never became active |
| `incomplete` | A process did not report within 30 s (also when `scada-tagd` built no generation, 13.5); it is named, with its `config_state` if it has one |

- **Not installed.** A process of the tag set that the install tree does
  not ship is not waited for. Which services are shipped is a list fixed
  when the install tree is built, never judged by looking for a file at
  apply time, so that a shipped service whose executable is damaged or
  missing still gives `incomplete`. The set of processes not installed is
  fixed at commit, shown to the user before they confirm (with the kind of
  apply, 13.4), and stored in `apply.json` and the history. The result is
  then `applied` or `late` as above, always shown with the line "not
  installed: <processes>", never silently. The list is the build's, not
  this contract's: in phase 2 it holds every process of the tag set whose
  executable the build does not ship, for example `control`, `cmd`,
  `alarm`, `hist`, `api` and `audit`; without it every apply of phase 2
  would end `incomplete`.

`reverting_at_boot` and `switched_back` (13.5) are states of `apply.json`,
not results: the refused version keeps the result it had, and the switch
back is recorded by its own history entry, `switch_back` (13.2).

The apply's history entry keeps the per-process times, so that the 2 s of
reference 15.2 and the 5 s of reference 5.5 are measured on every apply
(#108 reads them).

### 13.7 Driver processes with no channel

- Every driver service and `scada-io` is installed and enabled by its
  package and is always running, also when its protocol has no channel in
  the active version (it is then not in the tag set, section 12.2).
- Such a process finds no expanded file for itself in the active version
  (13.3), tells the service manager it is ready (its unit is of type
  `notify`, #105), keeps sending the watchdog notification as a running
  driver does (the main thread notifies whether attached or not, also
  between a detach and the next attach), logs once that it has nothing to
  run, attaches to nothing, and watches `active` as in 13.5. While idle it
  has no heartbeat and no tag, since it is not in the tag set; only the
  service manager shows it, which is correct. When a commit gives its protocol
  a channel, the new tag set holds its process; it attaches at G4 once
  `current` is a generation whose process table holds it, looking again at
  each change of `current` (it watches the base directory of the tag
  database too).
- When the last channel of a protocol is removed, its process is not in the
  new tag set: at G4 it detaches and idles.
- An idle driver costs one process with no worker and no connection. It
  never exits on its own, so the service manager never counts it against
  the restart limit of reference 14.4, and no privileged helper (`scada-sys`)
  is needed in phase 2 to start or stop drivers.
## 14. Conformance tests

The configuration schemas are accepted against a corpus of trees in
`libs/scada-conf/tests/corpus/` (P2-03 to P2-07). Each case is a tree and an
expected result: for a valid tree, the expanded tag list, the expanded files
of section 13.2 and the tag set with its `config_hash` for a fixed uid table;
for an invalid tree, the list of `(file, line, code)` it must give, in the
order of section 1.4. The tests run on x86-64 and ARM64.

1. Every example of this contract and of reference 12.3, assembled into one
   tree, is valid, and gives a pinned tag set and `config_hash`.
2. One tree per rule of section 10, each giving exactly its code at the
   expected line; a warning-only tree commits.
3. YAML subset and typing: an anchor, an alias, a merge key, a tag, two
   documents, a duplicate key, a duplicate after typing (`16` and `0x10`),
   `null`, `yes`, `True`, `010`, `+5`, `.5`, `1_000`, a byte order mark, a
   NUL, each refused with its code and the right column; `label: 0123` read
   as a string; `gain: 10` and `gain: 10.0` giving `int64` and `float64`.
   Also, each with its code and column (section 1.1): `Null`, `NULL`, `~`
   and an empty sequence item; `[a: b]`; `"\0"` and a surrogate pair
   written as two `\u` escapes; a tab in a plain scalar and on a blank line;
   U+FFFE; a column after a multi-byte character, counted in characters; a
   file with two errors giving the first only; a flow collection's closing
   bracket at its key's indentation, with its own message; a scalar at the
   scalar limit accepted and one byte above it refused (CF-113), for a
   block scalar whose content is blank lines too; a `control/*.st` file
   refused with CF-920 at 1:1 (section 9.3); an `int64` point with
   `divide_by: 10`, with a decimal `gain` and with `exponent_from` refused
   (CF-517), and with `divide_by: 1`, with an integer `gain` and with no
   `scale` accepted.
4. Limits: one case per limit of section 1.3, each refused before the work it
   bounds (a range `"1..9223372036854775807"` is refused without iterating;
   a tree that passes `limits.max_tags` stops expanding); a symbolic link, a
   FIFO and a path outside the grammar in the tree; 1,001 errors give 1,000
   and a count.
5. Error order: a tree with errors in several stages and files gives only
   the first stage's errors, sorted by section 1.4; a syntax error in one
   file still gives the schema errors of the others.
6. Expansion: a corpus of templates and instances (base and protocol
   template, `extends` to depth 4, parameters of every type, `when`, template
   and instance `disable`, `only`, `repeat` with one and two variables,
   irregular and empty ranges, overrides of maps and lists, exclusive
   groups, `replace: true`, an override that uses a `repeat` variable,
   appended `identify`, instance points) with the expected expanded tag sets;
   each step of the merge order of section 4.5 has a case where a different
   order would give a different result (#103).
7. An error inside an expanded instance names the instance and the template
   file and line (#103).
8. Name length: a prefix and point name of exactly 127 bytes is valid; 128 is
   CF-402 at the instance, naming the template line; the same for a generated
   tag (CF-403); a device name of 101 bytes is CF-212 (#119).
9. `heartbeat_check_ms` 400 with a `retain_now` tag is valid; 401 is CF-1010
   with its message (#96).
10. `retain_max_age` on an internal tag is valid with CW-510, and with
    CW-511 beside it on a unit with `time.sync.mode: none`; on an output
    mode tag (through an override), an authority tag, an alarm state tag and
    a counter it is CF-508 (#89).
11. Expressions: every operator and function of section 5.6 with every type
    it accepts and one it refuses; `250 / 1000` is 0.25; overflow and
    division by zero giving BAD with OVERFLOW; `worst` and `ignore_bad`;
    patterns, cycles, ambiguous attributes, reserved keywords. Syntax cases
    that must parse: `n IN 1..5`, `n IN 1 .. 2 * k`, `x.quality = GOOD`,
    `x.age > T#5s`, `flow.rate > 3.5`, `level.min`, `power.avg + power.max`,
    `energy.sum`, `in.flow`, `mod.x`, a tag named `sum`, `0x10 + n`,
    `16#FF`, `2 ** -3`, `-x ** 2` (as `-(x ** 2)`), `2 ** 3 ** 2` (as
    `2 ** (3 ** 2)`), `NOT level < 5` (as `(NOT level) < 5`, then CF-523 on
    an INT tag); and `for` values `1..inputs`, `0 .. n - 1`,
    `16#10..16#1F`; `a - -b` and `a * -b` (one unary operator after a
    binary one is allowed); `NOT x IN s` as `(NOT x) IN s` and `NOT a = b` as
    `(NOT a) = b`, both then CF-523; `ps1.pump-speed` as `ps1.pump - speed`,
    reported as an unknown name with a hint to `tag("…")`; `t#5s`,
    `Sum("ps1.*")`. Cases that are CF-520: `3x`, `5mod 3`, `x = 1or y`,
    `10ms`, `T#5S`, `0x1G`, `a < b < c`, `NOT NOT a`, `- -x`,
    `1 + 2..5`, a bare `1..5`, `x = 1..3`, `in`, `x IN`, `n IN 1..`,
    `1.`, `.5`, `x.`, `a == b`, `1..2..3` as a `for` value. CF-528:
    `9223372036854775808`, `-9223372036854775808`, `1e-400`. CF-529:
    `foo(1)`. `avg` of 3 and 4 is 3.5. The results
    are bit-identical on both architectures, except for the transcendental
    functions and `**`, which may differ by one unit in the last place.
12. Scaling and decoding vectors, shared with the driver framework's tests
    (driver interface contract): raw bytes plus a point give the value's
    bits, quality and flags, bit-identical on both architectures, for every
    raw type of Annex A.2 in every byte and word order, `field` with sign
    extension, `mod10k`, `epoch`, `datetime` in a repeated and a skipped
    local hour, exponents of −20 and 20, every `on_invalid`, a marker with
    `word_order: little`, `raw_range`, a double point with each shape and a
    `states` map, an enumeration with an unknown code, a counter's wrap,
    saturation and decrease, and the inverse scaling of section 7.2 (12.5 kW
    on 0.1 kW is raw 125; a NaN request is refused; a `{ raw: 0x7FFFFFFF }`
    release is written as it stands; on an INT64 target with no `scale`,
    2^53 + 1 = 9007199254740993 is written as 9007199254740993, and with
    `gain: 3` a value of 9007199254740995 gives raw 3002399751580331, while
    9007199254740996 is refused as not divisible; 2^63 − 1 on INT64 and
    2^64 − 1 on UINT64 with no `scale` are written exactly; the driver
    framework's tests use the same vectors).
13. Tag set: the same tree in a different order of files and entries, and
    with files renamed (where names allow), gives the same `config_hash`; a
    tree that changes only an alarm limit, a poll period, a scale or a
    logging setting gives the same `config_hash`; a tree that adds one tag
    gives another (#101, tag database conformance test 20). Every tag set
    the corpus builds passes `scada::tag::validate`; a tree beyond a limit of
    tag database contract 14 is refused with its file and line. A channel of
    100 tags gets a ring of 1,024 entries, one of 1,000 tags 4,096 (section
    12.3).
14. Short names: the corpus pins `C()` and `T()` of a short and a long name;
    adding, removing, reordering and renaming one channel or task leaves
    every other owner and queue name unchanged; two long names given equal
    short names by a test hook are CF-1006; the name map lists every
    generated name.
15. `config_id` is the same for one tree on two uid tables, where
    `config_hash` differs; it changes with any byte of any file, also when
    only the line ends change from LF to CRLF.
16. Apply (#102), against the step tables of section 13.5: a power cut
    simulated before and after each commit step leaves the old or the new
    version active, never a mixed one, and the next start removes the
    partial directory; a reload reports `applied` within 2 s; a restart
    commit keeps every driver polling until RETIRING (a simulator counts
    requests without a gap longer than one period before G3); a driver
    restarted between G1 and G2 runs the old version's expanded file and
    moves at G3; `scada-tagd` restarted between G1 and G2 builds the new
    generation; a tag set that fails to build at G2 sends `active` back and
    reports `failed`, with no RETIRING seen; a driver started with no
    channel reports ready, stays running, and attaches when a commit gives
    its protocol a channel; a second commit during an apply is refused; a
    second `scadactl config` command while one holds the lock waits, then
    fails with its message, and never interleaves; a power cut between the
    two renames of commit step 3, and during a switch back (`reverting`),
    is recovered as the step table says; a retention cut between the rename
    to `.del` and the removal leaves no version under its own name half
    removed; the history gains a `started` entry and one result entry per
    commit, rollback and automatic commit (a switch back is the result
    `failed` of the refused version), and none is lost to a power cut after the command
    reported; a process of the build-time list "not installed" is not
    waited for and is shown. Also: each row of the power-cut table is run by
    the oneshot it names (`--recover` before any service, `--observe` after
    `scada-tagd`); a commit writes its `started` entry before the link
    moves, a failed append refuses the commit with nothing moved, and the
    result entry is written once even when recovery finishes the record
    after a power cut; a refused version stays until it falls out of
    `conf.keep_versions`, and a version number is never given twice, also
    after retention or a power cut removed the highest; a committing command
    killed during the observation leaves `apply.json` `started`, which the
    next command finishes before its own work, and a commit is refused only
    while another command holds the lock; the first start commits the
    packaged tree as version 1 and records its result; the author of a
    commit is the real uid of the command (also under `sudo`, where
    `SUDO_USER` is ignored); a power cut after commit step 2 with and
    without the `started` entry, each row of the table, leaves no version
    under its name and the result `not applied` exactly when the `started`
    entry exists; a hard link in a tree to stage is refused; with no
    generation after a boot, a valid refusal record of `scada-tagd` makes
    `--observe` switch back and record `failed`, no record and no
    generation after 30 s give `incomplete`, and a stale (another boot id),
    foreign (another `config_hash`, owner or mode), linked, FIFO or
    malformed record causes no switch back; a damaged or unreadable
    `apply.json`, and a missing one beside a history with a result, stop
    `--recover` with an error and delete no version; a staged tree is
    readable by the dropped validation child; a slow first build after a
    boot is waited for and not reported `incomplete`; `--observe` exits 0
    after `incomplete`.
17. Protocol validation (section 13.1): one tree per CF-65x code of Annexes A
    and B, refused at validation with the configuration's file and line.
18. A tree of format 0 (a test format) is migrated to format 1 by a test
    migration, keeping the comments of lines it does not change.
19. Modbus (Annex A): addresses of every type and order, overlaps between
    devices with shared unit ids (refused and allowed cases), point-level
    unit ids, functions outside the supported set, side-effect ranges shared
    by several points and refused across poll groups, `device` paths and
    duplicates, literal addresses only; `lost_after_timeouts` outside 1 to
    10 refused.
20. Local I/O (Annex B): lines and channels named by label, refused by
    number; outputs without `at_start`; an explicit `every_cycle` gives
    CW-660; an output line that no output targets gives CF-663; a
    simulator channel gives CW-664; each profile rule of B.3 broken gives
    CF-665, and each profile it allows is accepted (0.26); a chip named
    by number (`gpiochipN`) or by a `/dev/` path gives CF-666 (0.26.1);
    a file with an output gives CW-668 from 3,500 points and CF-667 above
    18,000, and one without outputs neither (0.41); a chip label or line
    name of 32 bytes or more gives CF-669, one of 31 bytes none, counted in
    bytes (0.45); an output whose target is a line of a `gpio` or
    simulator channel with `scan: helper` gives CF-671 in the check
    mode, and the same tree at `scada-io`'s start
    runs that channel as not run beside a simulator channel that runs
    (0.57, 0.64); an output on a `gpio` channel with `auto` or
    `every_cycle` is accepted by both, the second with CW-673 (0.64); an analog input's `filter` and `clamp` give no code (0.60;
    CF-670 of 0.58 is withdrawn); `invert: true` on
    an input or an output line gives CF-672, `active_low` and `invert:
    false` none (0.59); a line, chip or
    IIO channel that is not present gives no
    validation code (the check mode opens nothing, test 22); the stop step's set (outputs with `on_shutdown` `safe` or
    `release`) read from an expanded file. The behaviour (control loss,
    shutdown, the stop step after a crash, `at_start`) is tested by the
    driver interface contract's tests with the simulator backend reporting
    line levels.
21. Expanded file (section 13.3): for every tree of the corpus, the compiled
    configuration of every process from the tree in memory equals the one
    compiled from its expanded file written and read back; `10` and `10.0`,
    a 64-bit pattern and a decimal keep their type and value; a file over a
    limit, of another `format_version`, or cut short is refused as a whole;
    so is a format-1 file without `process_settings`, `authority` or
    `sources`, or with one of them outside its form; each process's file
    carries the settings, the authority of its outputs and its sources as
    resolved from the tree, with a tree that writes every setting and an
    area with a local panel among them.
22. Check mode (section 13.1): a protocol's `--check` on a tree of test 17
    gives the same codes and locations as the corpus; a check that crashes,
    exceeds 10 s, passes its memory limit of 512 MiB or exits 2 is CF-1012
    and the tree is not committed, and the caller keeps running; the system
    calls of a protocol's real check mode (traced, with that driver's
    tests: #104 for the first) open no socket and no device; two
    processes checking at once on one `check/` run their children one at a
    time, and one that cannot take the host lock in time is CF-1012
    "another check is running"; the checker can neither write descriptor 3
    nor open its file again for writing. Run as
    root (`ctest --preset root`): the child's real, effective and saved uid
    are `scada-check`'s and not 0, so are its gids, it has no supplementary
    group and no capability, an attempt to raise `RLIMIT_DATA` fails, and a
    parent-death signal is set; a missing `scada-check` user, or one whose
    uid or gid is 0 or whose gid is `scada`'s, is CF-1012 with no checker
    run; the validation child is dropped the same way, reads the staged tree
    only through the descriptor it is given, and writes no file.
23. Fail-safe defaults (ruling O-12): in the expanded file, a `single` and a
    `double` output on a protocol driver with `safe_state: off` and no
    fail-safe key get `on_control_loss: { action: safe, after: 30s }` and
    `on_shutdown: hold`; the same with `safe_state: hold`, a `dangerous`
    target, and a `setpoint` keep `hold` for both; a `scada-io` output gets
    `on_shutdown: safe` and `after: 0s`; an explicit `on_control_loss:
    { action: hold }` on a remote switching output with `safe_state: on`
    gives CW-721, an explicit `on_shutdown: hold` does not; every example of section 7.2 validates
    with no warning. The behaviour of the refresh value 3 and of 2 after
    an unknown outcome (ruling X-5), and of `<output>.failsafe` 3, is tested by the driver interface
    contract's tests.
24. Scan period (section 13.3, D-317). In `io`'s expanded file,
    `scan_period` is:
    - `10ms` for a tree without `control/tasks.yaml`;
    - `10ms` for a `tasks.yaml` whose `tasks` is empty;
    - `50ms` for tasks of `1s` and `50ms`;
    - `50ms` for two tasks of `50ms`;
    - `20ms` for a task of `20ms` with no program;
    - `100ms` for one task of `100ms`;
    - `100ms` for one task of `1s` (the cap);
    - `100ms` for one task of `1h` (the cap).

    Each is pinned in the corpus. The expanded file of every other
    process has no `scan_period`. The loader accepts `10ms` and the upper
    end of the range, `100ms`. It refuses each of these, and no other
    check reaches them:
    - an `io` file without the key;
    - out of range: `9ms`, `101ms`, `3600000ms` and
      `18446744073709551616ms` (2^64, one more than 64 bits hold);
    - outside the canonical form: `0ms`, `010ms`, `+10ms`, `-10ms`,
      `1s` and `1.5s`;
    - a protocol driver's file with the key.

**Fuzz targets** (`CLAUDE.md`: every parser of outside input): the YAML
subset parser, the expression parser, the structured-text parser and the
template expander (a fuzzed tree in, an expanded tree or located errors
out, within the limits of section 1.3) and the loader of the expanded file
(section 13.3) and the parser of the check mode's output (section 13.1),
each with a seed corpus taken from
the conformance corpus (#100).

**The 300-device test (#108)**, proposed composition, so that it covers
what the reviews found at scale:

- 200 Modbus TCP inverters on 10 gateway channels of 20 units each, at
  100 ms device pacing (CW-606 shows for one of them), 20 devices of one
  gateway dead (the many-dead-devices case) and one dead unit behind
  another gateway, whose 19 live units must stay GOOD with no reconnect;
- 80 Modbus TCP devices with a connection each (80 owners: the ring and
  queue figures of section 12.3);
- 20 Modbus RTU devices on 2 serial lines at 19,200 bit/s, through
  pseudo-terminals (which do not test line timing; that is the board test
  of #41);
- pass: the achieved `period.<group>` of every live device within 10 % of
  its configured period, with the database size and process memory
  reported. This is the one composition; the driver interface contract
  cites it.

## 15. Rulings of the product owner, 2026-11-23

The product owner ruled on 2026-11-23: every ruling of this contract and of
the driver interface contract is decided as drafted, on the recommendation
of the committee of the lead session (C++, SCADA and Linux reviewers, three
passes over versions 0.1 to 0.3), with three changes: X-5, O-12 and the value
3 of `<output>.failsafe` (R-11 of the driver interface contract). Each
ruling has one id across both contracts. The places in the text that
depended on a ruling now cite it as "(ruling X-n)" or "(O-n)". Recorded in
`docs/decisions.md`, D-104.

| Id | Question | Ruling | Reason | Options not taken |
| --- | --- | --- | --- | --- |
| X-1 | A select on the device, where reference 6.4 assumes none | A native select per device and point, declared by the protocol; Modbus coil roles reserved (section 7.2, `native_select`) | Devices that hold their own selection must be served; safety review | Reference 6.4 literally |
| X-2 | Channels opened by the device | `role` with only `connect` in phase 2; `listen` reserved; client or master only | Keeps the direction open without a server role | Listening channels now; a server role |
| X-3 | One device on a main and a backup connection | None in phase 2; `connections` reserved | No phase 2 device needs it | A device under two channels |
| X-4 | Several devices on one device address | Devices may share a unit id with disjoint data; a point-level unit id; one failure count per (channel, unit id) (A.3) | Gateways and loggers present several devices on one address | One device per address; sub-devices |
| X-5 | Refreshing a setpoint | The driver refreshes an accepted setpoint under its request's record, `setpoint` only, visible in `<output>.refresh`. **Changed by the owner:** a newer request that is refused does not end the refresh of the old value; a newer request with an unknown outcome ends it (section 7.2) | The SCADA reviewer's position: a passing refusal must not drop a standing limit; an unknown outcome is not retried (reference 14.4) | A record per refresh; no refresh |
| X-7 | Device select windows shorter than the operator's select | Per output `native_select: at_select` (validated, CF-704) or `at_operate` (CF-716) | Both device kinds exist; safety review | The gateway select never longer |
| X-8 | Several protocols of one device type | One protocol per template on a protocol-free base template; `bindings:` reserved (4.1) | Simple to validate now, room for more | Several per template now; independent templates |
| X-9 | A safe or release value for a remote setpoint | `on_shutdown` and `on_control_loss` with `hold`, `safe`, `release` (7.4) | A setpoint often has a value that releases the plant | Stop refreshing only |
| X-12 | Who sets device clocks | Nobody in phase 2; `time_sync` reserved | Avoids setting a device from an unsynchronised unit | A service, off by default |
| X-13 | Unservable pacing: error or warning | A warning (CW-606, CW-608) | The estimate is approximate; the reviewers differed | An error when the estimated cycle exceeds `max_age` |
| X-14 | Feedback with four states | Double-point feedback accepted (5.3) | Switchgear reports intermediate and faulty | Two BOOL tags |
| X-15 | Point lists from device files | Generated files are accepted as templates; no importer in phase 2 | Keeps tools outside the contract | An importer now |
| X-16 | Settings edits and setting-group switching | Group switching as an `on_only` output; settings edits out of scope | One command, no settings model | Both out |
| X-17 | Modbus function codes | A minimum set with a per-device `functions` list (A.1) | Many devices lack some functions | All of reference 6.4 required |
| O-1 | Fail-safe writes and "no audit, no action" | A fail-safe write is made, then journalled best-effort (7.4; driver interface 8.13.5) | Reference 6.5 governs; the audit service may be down in the same failure | Wait for the event record |
| O-2 | AUTO writes while `scada-cmd` is down | The stored mode AUTO is used when OWNER_DOWN is its only defect (driver interface contract) | The mode cannot change while `scada-cmd` is down. Tag database contract 6.2 returns the stored value under the OWNER_DOWN overlay, so the driver can read it; the rule of when to use it is the driver interface contract's (5.2) | Refused, fail closed |
| O-3 | One stalled channel ends the driver process | Accepted for phase 2; `process_group` reserved | Simple supervision; the restart limit covers it | Several processes per protocol now |
| O-4 | The real-time tier in phase 2 | Only `scada-io` and `scada-control`; `scan_group` reserved in both contracts (12.2) | A 10 ms Modbus scan is not reachable at common serial rates | Real-time Modbus drivers |
| O-5 | Where the active tree lives | Versions under `/var/lib/scada/conf/`, `/etc/scada` a link to the active tree (13.2) | The root file system is read-only (reference 4.4, 14.5) | Files in `/etc/scada` |
| O-6 | `config_hash` depends on the unit's uids | As drafted, with `config_id` for comparisons across units (12.2, 12.8) | Tag database contract 1.0 stores uids | User names in the tag set |
| O-7 | Host names for TCP channels | Literal addresses only in format 1; names reserved; NTP servers may be names | A resolver call on a worker has no deadline | Names resolved off the worker |
| O-8 | Owner and queue names | Generated short names: the name, or a readable prefix and a hash (12.3) | Fits 31 bytes without limiting user names | Shorter user names |
| O-9 | Session steps with secrets | Out of phase 2; `session` reserved | Needs the security review of phase 4 | In phase 2 |
| O-10 | A device's communication heartbeat register | Not in phase 2; a device key reserved | No surveyed device documents one; `refresh` covers setpoints | In phase 2 |
| O-11 | The version store | Plain version directories handled by `scada-conf` (13.2) | No GPL program (`CLAUDE.md`); writes synced as reference 14.5 asks | A Git repository |
| O-12 | Defaults of remote switching outputs on control loss and shutdown | **Changed by the owner, option (b):** a `single` or `double` output on a protocol driver whose `safe_state` is `off` or `on` defaults to `safe` on control loss after 30 s; at an orderly stop it defaults to `hold` (a further ruling of the same day); otherwise `hold` for both (7.2, 7.4) | A switching output does the same job on remote I/O as on a local line (reference 6.5); 30 s ride through a supervised restart of `scada-control`; `hold` at a stop keeps a driver stop or update from stopping pumps, so a driver stopped and not started again leaves such outputs as they were | `hold` with a warning (the draft) |
| O-13 | How a commit reaches the services | Every service, `scada-tagd` included, watches the `active` link; no signal and no helper (13.5) | Needs no privilege; a lost event costs at most 5 s | The reload signal through `scada-sys` |
| O-14 | Reserved words in expressions | Only the operator words and literals, only as a one-segment name; function names only before `(` (5.6) | Keeps `x.quality` and common point names | Every keyword and function name reserved |
| O-15 | Write groups | None in this version | Tag database 1.0 has one value per request | In phase 2 |
| O-16 | Pulses timed by the unit | Not in this version (CF-720); in the device, or a control program with a timer block | The off write may fail and leave the output on | A framework pulse with an off write |
| O-17 | How `scada-conf` runs a protocol's validation | The driver executable's check mode as a child process (13.1) | A protocol's licence and faults stay in its own process (D-81) | `scada-conf` links every protocol library |
| O-18 | A writer late into a new generation | Sends its `hold` outputs safe after `data_plane.generation_change_limit`, measuring it itself; removed outputs get their old `on_shutdown` (13.5) | Reference 5.5; a writer slower than the limit trips its `hold` outputs on every tag-set change, which the owner accepted | Hold whatever the duration, alarm only |
| O-19 | `scada-tagd` hangs during a tag-set change | Nothing is made safe; the old configuration stays in force; the apply is `incomplete` and completes when `scada-tagd` restarts (13.5) | Control is not lost; switching back would race a resuming `scada-tagd` | Switch `active` back after the limit |
| O-20 | After the stop step of `scada-io` releases a line | Nothing is promised: a deployment requirement (Annex B.4) | The kernel promises no level for a released line | A process that keeps holding the lines |
| O-21 | Switching outputs without `interlocks` | The key is required; an empty list is allowed (7.2), without a warning since 0.32 (D-365) | A missing interlock must be a decision, not an omission | Optional key |

The rulings of the driver interface contract that this contract uses:
X-6 (replayed events, deferred to the historian contract), X-10, X-11, and
R-6 (SUBSTITUTED for values substituted by configuration and forced at the
device, not for `keep_last`), R-7 (contraction off, D-98), R-11 (fail-safe
writes repeated until confirmed; `<output>.failsafe` value 3 for an action
given up, added by the owner), R-13 (no RS-485 direction control in phase
2), R-15 and R-17 (`lost_after_timeouts` and a close the driver makes
itself), R-16 (`local_blocks_auto` fails closed) and R-18 (control lost).

### 15.1 Rulings of the product owner on #102, 2026-11-30

The product owner ruled on the four questions of #102 (recorded in
`docs/decisions.md` by the slices of #102 that first need each):

| Id | Question | Ruling | Reason | Options not taken |
| --- | --- | --- | --- | --- |
| C-1 | Who may change the configuration | Root only, in phase 2: `scadactl config` runs as root and does the work through `libscada-conf`; no socket, no group for configuring, no peer credentials; the author is the real uid mapped to a name; the store is root's, group `scada` reads (13, 13.2) | The simplest form until the API brings its own permissions | A `scada-conf` service with a socket and a configuring group |
| C-2 | The record of commits before `scada-audit` | `scada-conf` keeps its own history, appended only, until phase 4 (13.2) | Reference 12.4 needs author, time and comment for every commit now | Waiting for `scada-audit` |
| C-3 | Confinement of the check child | As amended by the owner on 2026-11-30: a separate process with the resource limits of 13.1 that drops to the unprivileged user `scada-check` (not in group `scada`) before `exec`, and is never run as root; no sandbox in phase 2; the known risk is that it can read world-readable files and open sockets; to be decided again with the API or in phase 4 (13.1) | A crash or a blow-up of memory must not take the caller down, and the limits hold only for an unprivileged process; further confinement needs kernel features, decided later | Running it as root under the limits alone (the first ruling); Landlock; namespaces; seccomp; the service manager's sandbox |
| C-4 | This contract's 0.10 | Accepted, except what conflicts with C-1 to C-3 (section 17) | | |

## 16. Differences from the reference document

None of these changes what the product is; each is listed so that a reader of
the reference finds it.

1. One channel per file in `drivers/<protocol>/`, its file name equal to the
   channel's name; templates without subdirectories (reference 12.1:
   `drivers/<driver>/*.yaml`, `templates/*.yaml`).
2. Any file not listed in section 1, also a reserved one or an editor's
   backup, is an error.
3. `enums.yaml` is a file of the tree.
4. `format` in `system.yaml`, optional while the tree is of format 1.
5. Command queues per driver process and source as reference 5.1, with
   generated short names for owners (O-8); event queues per control task
   (`events.control.<T>`) and per driver.
6. A disabled channel or device keeps its tags.
7. `config_id` beside `config_hash`; `config_hash` depends on the unit
   (O-6).
8. `interlocks` required on switching outputs (reference 12.5 does not ask
   for it); interlocks per direction.
9. New output keys: `native_select`, `refresh`, `on_control_loss` with
   `release`, `auto_deadband`; point keys `storage` (required),
   `write_limits`, `dangerous`.
10. A point-level `unit_id` and devices that share a unit id (reference
    12.5, "no overlapping or duplicate device addresses on a channel"; X-4).
11. `heartbeat_check_ms` at most 400 in every tree with an output or an area.
12. Adding or removing an alarm, an output or a tunable parameter restarts
    the data plane (implied by reference 5.4).
13. The active tree is under `/var/lib/scada`, `/etc/scada` a link to it,
    and versions are plain directories, not Git (reference 4.4, 12.4; O-5,
    O-11).
14. Fail-safe writes do not wait for an audit record (reference 5.3, 8.2;
    O-1).
15. Output status value 6, ACCEPTED_UNVERIFIED (reference 8.1 lists 0 to 5).
16. SUBSTITUTED is also set for a value substituted by configuration and
    for a value the device reports as forced (R-6 of the driver interface
    contract). Resolved against the tag database contract: 1.1, section 6,
    defines the flag so (#151); kept as the record, the number is cited.
17. Only `control` and `io` are real-time in phase 2 (reference 4.3 includes
    "any driver assigned to a fast poll group"; O-4).
18. The expression grammar departs from IEC 61131-3 in `**` and repeated
    unary operators, and `/` is true division (section 5.6).
19. `realtime.cpus` is in `system.yaml` (reference 4.3 leaves the place
    open; the real-time threads of every process use it).
20. A commit reaches the services by a watched link, not by the reload
    signal of reference 5.5, and `scada-tagd` starts the generation change
    itself when it sees a new tag set (section 13.5; O-13).
21. Fail-safe writes are repeated until confirmed (reference 14.4 says
    nothing on repeats; section 7.4, R-11 of the driver interface contract).
22. `latch` is reserved: it behaves as `single` (reference 8.1 lists it).
23. Remote switching outputs (`single`, `double` on a protocol driver, with a
    `safe_state` of `off` or `on`) default to `safe` on control loss after
    30 s (reference 14.4 offers "hold, or go to safe state after a
    timeout"); their `on_shutdown` default stays `hold` (ruling O-12).
24. A refused newer request does not end the refresh of an accepted setpoint
    (reference 7.2 and 8 say nothing on it); a newer request with an
    unknown outcome ends it (ruling X-5).
25. In phase 2 only root changes the configuration, by `scadactl config`
    through `libscada-conf`; there is no `scada-conf` service that takes
    requests (reference 11.1 has the API call `scada-conf` over a local
    socket; reference 3.2 has `scada-conf` signal the processes) (section
    13; ruling C-1). So `scadactl config` is no client of the API and needs
    no SCADA login (reference 11.5), and the permission "edit configuration"
    of the Engineer and Admin roles (reference 13.1) is held by root alone
    until the API.
26. `scada-conf` keeps the record of commits itself until `scada-audit`
    does (reference 12.4, 13; ruling C-2).
27. The check child of a protocol, and the child that validates an
    untrusted tree, run as the unprivileged user `scada-check` under
    resource limits and are not sandboxed in phase 2 (reference 4.2 asks
    systemd sandboxing of services; these are children, not services)
    (section 13.1; ruling C-3 as amended).
28. `scada-conf` is not one process started after `scada-tagd` (reference
    4.2's start order): the oneshot `scada-conf --recover` runs before every
    service, so that `active` names a whole version when `scada-tagd` reads
    it, and `scada-conf --observe` runs after `scada-tagd`, beside the
    drivers (section 13).
29. Reference 12 has `scada-conf` the only process that writes the tree. In
    phase 2 the writers of the store are `scadactl config`, run as root, and
    the two `scada-conf` oneshots, all through the same code of
    `libscada-conf`; no other process writes it (section 13).

## 17. Change log

| Version | Date | Change |
| --- | --- | --- |
| 0.1 | 2026-11-22 | First draft (issue #98, P2-01), from the outline in `README.md`, reference 1.1 and the device survey of 2026-11-22 (not in the repository). Decisions D-69 to D-80. |
| 0.2 | 2026-11-22 | Committee review of 0.1 (C++, SCADA, Linux) and the lead's directions: this contract owns every key (section 4.10, Annex C); scalar typing and limits (1.2, 1.3); validation stages and order (1.4); the expression grammar completed, `/` true division, logical operators BOOL only (5.6); merge rules for expressions, exclusive groups and `replace` (4.5); `only`, template `disable`, `bit_order` required, `storage` required, `write_limits`, `invert`, `restart_indication`, `device_time` with trust; `timeout` defined (4.11); side effects on register ranges (A.4); command kinds and inverse scaling (7.2); one set of fail-safe keys (7.4); queues per driver process, readable short names, owners per thread, rings sized per owner (12.3); `config_id` details; Apply (13); the `io` schema (Annex B); open rulings with the committee's recommendation (15); differences from the reference (16). Decisions D-69 to D-80 revised, D-100 to D-102 added (D-81 to D-99 are the driver interface contract's). Migration: none (draft). |
| 0.3 | 2026-11-23 | Delta check of 0.2 (C++, SCADA, Linux) and the lead's directions, agreed with the driver interface draft: one apply sequence, triggered by the watched link, with step tables, power cuts, the report and idle drivers that never exit (13.4 to 13.7, D-100); the driver's check mode instead of linked protocol libraries, and the expanded file's format (13.1, 13.3); a changed uid makes a new version (13.2); `lost_after_timeouts` split into write and read cases (4.6); `timeout` cites the driver interface's frame time (4.11); the grammar fixed (no range as an operand, reserved words only as one-segment names, `0x` literals, literal bounds) and checked mechanically (5.6, D-78); `avg` REAL; `keep_last` UNCERTAIN and STALE, then BAD; `states` integer keys; exact integer inverse scaling; `double` targets INT64; `safe_state` per kind; `latch` reserved; fail-safe writes repeated (`failsafe_retry`, `<output>.failsafe`); `local_panel` as an input tag; shared command registers; `only` in templates; joined `repeat` bindings; the stage of each code; `scan: auto`, the stop step and `at_start` in Annex B; NTP host names allowed; rulings O-5 split, O-11 to O-17 added, one id per ruling across both contracts. New codes CF-422, CF-528, CF-529, CF-640, CF-718 to CF-720, CW-721, CF-1012, CW-1013, CF-1014, CW-1015, CW-660, CW-661; CF-660 and CF-661 removed. Migration: none (draft). |
| 0.4 | 2026-11-23 | Third pass on 0.3 (C++, SCADA, Linux) and the lead's directions, agreed with the driver interface draft: the fail-safe state machine is the driver interface contract's (8.13) and 7.4 cites it; new keys `control_attach_grace`, `failsafe_max_refusals`, and `failsafe_retry` as the first interval of a back-off; owner and meaning of `<output>.failsafe`; removed outputs and slow writers at a generation change (13.5, O-18); the `scada-tagd` hang (O-19); stages 6 and 7 swapped so that the check reads the bytes the driver reads; `apply.json` against the link after a power cut; the kind of apply against the running generation; reports paired with their `config_id`, state 3, `incomplete` after 30 s; check mode enforcement, re-check after a driver update, expanded-file limits, format version, computed values, JSON subset, load thread; CW-661 removed (validation opens no hardware); idle drivers keep the watchdog; exact integer inverse scaling with no `scale`; CW-721 only when both keys are absent; CF-722, CF-723, CF-1016; lexical rules (abutting tokens, case); corpus cases; `lost_after_timeouts` quotes the driver interface rule word for word; `apply.json` by rename, the switch back after a refused G2, a power cut before it, the first start, retention (`conf.keep_versions`); check-mode enforcement without privilege; re-check in the update's health check; the stop step's version, form and bound; `auto` by ancestor bus; A.3 and A.5 on shared command registers; rulings O-18 to O-20, X-5 dissent, consequences of O-13, R-11, R-16, R-17. Migration: none (draft). |
| 0.5 | 2026-11-23 | Rulings of the product owner of 2026-11-23 (section 15): every ruling as drafted on the committee's recommendation, with three changes: X-5 (a refused newer request does not end the refresh, an unknown outcome ends it; `<output>.refresh` value 3), O-12 (remote switching outputs default to `safe` on control loss after 30 s and to `hold` at an orderly stop; CW-721 now warns on an explicit hold on control loss), `<output>.failsafe` value 3 for an action given up. Every "open" marker replaced by its ruling; status accepted for phase 2 implementation; reference architecture 1.2; differences 23 and 24; test 23. Migration: none |
| 0.6 | 2026-11-23 | Corrections found while P2-03 (#100) implements the contract, agreed with the lead: CF-102 arises in stage 3 at the line of the name key, not in stage 1 (a file name can only be compared with its name key once parsed); CF-111 for keys equal only once typed arises in stage 3, which types them; a `value_type` of `int64` or `uint64` needs an integer scaling (CF-517, 4.7, 10.5), so the exact-integer write of 7.2 covers no `scale` and integer `gain` and `offset` only, and read and write of an integer point are exact inverses (the gap was found by #104); `divide_by: 1` and an absent `divide_by` are integer scalings (4.7); the keywords of the schema files, the project keywords `x-scada-*` and their types, with the types of the protocol, template and point files and the two expression forms (Annex C), and the expression syntax codes in stage 3; the YAML subset in detail (1.1, D-106): one stage 2 error per file, columns in characters, `Null` and `NULL`, the `\0` and surrogate escapes, `[a: b]`, tabs, U+FFFE and U+FFFF, and a flow collection's closing bracket; structured text is not available in this version, and every `.st` file is CF-920 at 1:1 (9.3); the corpus cases of these (test 3); `libscada-conf` for `libscada-config` (13.3). Migration: none (no tree of format 1 is deployed yet) |
| 0.7 | 2026-11-26 | Tag database contract 1.1 (#151, D-143): the header, 12.3 and 12.6 cite 1.1, whose owner-name rule does not depend on the number of owners of a process; an owner keeps its name when its process gains or loses other owners (12.3, 12.6); 4.7 and difference 16 of section 16 cite the wider SUBSTITUTED of 1.1, section 6; 5.2 and CW-510 tie the effect of `retain_max_age` to the library part of the bound (#89), not to the version, and 5.2 says what age the bound is judged on. Migration: none. No owner, queue or tag name of this contract changes, and so no `config_hash`; the owner names of 12.3, `<process>` beside `<process>.<writer>` owners, were refused by tag database contract 1.0 and are accepted by 1.1, so `scada-conf` and `scada-tagd` are built to 1.1 before a tag set uses them. |
| 0.8 | 2026-11-29 | Rulings of the product owner on #136 (#101, D-162): `tagd` has its process owner, for `sys.proc.tagd.*`, as every process has (12.3); `tag-set.json` is in the tag-set file format of `libs/scada-tag/README.md`, the JSON format of phase 1 made permanent (13.2). Migration: `config_hash` changes for every tree, because the tag set gains the owner `tagd`. No unit runs a tag set of 0.7, so no generation is reused across the change. |
| 0.9 | 2026-11-29 | Tag database contract 1.2 (#89, D-171): the header cites 1.2; 5.2 says that the age `retain_max_age` judges is the downtime of the owner's process, and, with the CW-510 row, ties the effect of the key to the service that passes the bounds (#101), since the library part is implemented. Review of PR 209: 5.2 gives the range `5m` to `3650d` with CF-204, as `scada-conf` has refused a bound below 5 minutes since slice 7f of #100, and the error bound of the age as tag database contract 12 states it; the message of CW-510 names the owning service, not #89. Migration: none. No key or default changes; the message of CW-510 changes. |
| 0.10 | 2026-11-30 | Rulings of the product owner on #102 (section 15.1, C-1 to C-4, C-3 as amended the same day) and the lead's errata from the #102 committee and its review of 0.10: who `scada-conf` is in phase 2 (13): root only through `scadactl config`, no service, socket or configuring group, the author the real uid, and two boot oneshots, `scada-conf --recover` (the store, before the services) and `scada-conf --observe` (the reports, after `scada-tagd`), with the power-cut table naming which does each row; commit step 3 `fsync`s `/var/lib/scada/conf/` between the rename of `apply.json` and that of `active` (13.4, an erratum: POSIX does not order two renames); the switch back after a refused G2 in the same order, with state `reverting` (13.5); start-time recovery from `apply.json` and the `.tmp` and `.del` names, never from "newer than active"; retention by way of `<k>.del`, a refused version kept until it falls out of `conf.keep_versions`, version numbers never reused (13.2); the history: a `started` entry before the link moves and one result entry per version, its framing, rotation and origins, the record until `scada-audit` (13.2); a `started` apply whose holder is gone finished by the next command, `APPLY_IN_PROGRESS` only while another holds the lock (13.4); the store lock, 0600 root, close-on-exec, a 60 s wait (13.2); `staging/` 0750 root:`scada-check` and `stage` refusing symbolic and hard links (13.2); "not installed" from a build-time list, fixed at commit, shown and stored (13.6); the check child and the validation child drop to the user `scada-check` before `exec`, with the checks before the fork, the order of steps, the checks after it, a test build's skip, each child's limits (512 MiB for the check child) and the remaining risk (13.1); the oneshots' units and order (13); every power-cut row from commit step 1 to the switch back, the cut after step 2 included (13.4, 13.5); `scada-tagd`'s refusal record when no generation exists, in `/run/scada/tagd/` (13.5); `staging/` group `scada-check`; recovery that never deletes on an unreadable `apply.json`; the start of `--observe`'s 30 s and its exit status; `process_settings` in the expanded file, format 1 (13.3); `limits.rate` on a `wo` target refused by validation, new code CF-724 (7.2, 10.7); tests 16, 21 and 22 extended; differences 25, 27 to 29. **Migration:** a tree with `limits.rate` on an output whose target is `wo` is refused from 0.10 on (CF-724); no such tree is deployed, since no driver writes a `wo` target before #136. No other tree changes: no other key, default, code or `config_hash` changes. Store layout: `history` and `lock` are new files beside the versions, and the store is owned by root, group `scada`, instead of the `scada-conf` user; no unit has a version store yet (#102 builds the first), so nothing on disk moves. Expanded file: `process_settings` joins format 1 as a required section, so `format_version` stays 1. This holds because no driver reads the expanded file before 0.10: the writer and loader merged with #222 lack the section and are used by tests only, and slice 102c adds it to both before #104 and #107 read the file; from then on, a reader refuses a format-1 file without `process_settings`. The check of CF-724 is #136's, not #102's. |
| 0.11 | 2026-11-30 | Approved by the product owner on #102 (2026-11-30): the expanded file carries what the driver framework needs, resolved, so that a driver defaults none of it (13.3): each output's area authority for check 6, in a table `authority` beside the outputs (7.1); the sources of the process's command queues, `sources`, in the order 12.3 now fixes; and `process_settings` as 0.10 gave it, with its ranges and `io_priority` for `io` only. All three are required parts of format 1. The file is self-contained for enumerations: the tables of `enums.yaml` that its points name stand once in a root section `enums`, and the loader refuses a name found neither there nor in the device's `enums`. CF-641 to CF-649 and CW-641 to CW-649 reserved for the shared driver framework, a second line behind validation (10.6). Test 21 extended. **Migration:** no tree changes: no key, default, code of validation or `config_hash` changes. Expanded file: `authority` and `sources` join format 1 as required parts beside `process_settings`, and the root map may have `enums` after `outputs`, so `format_version` stays 1. This holds because no driver reads the expanded file before 0.11: the writer and loader merged with #222 lack all three and are used by tests only, and slice 102c-1 of #102 adds them to both before #104 and #107 read the file; from then on, a reader refuses a format-1 file without them. No unit has a committed version yet (#102 builds the store), so no stored file is rewritten. |
| 0.12 | 2026-11-30 | The output of a protocol's check mode (13.1) is a line form of tab-separated fields with notes, a final `more` line, escapes for C0, DEL and C1 control characters, and every error before every warning; its file must be one of the expanded file's `files` table; exit 2 covers an expanded file that does not load. This replaces the reference to the format of `scadactl config validate --json`. The check child and the validation child get `RLIMIT_NPROC` 1, and the children run one at a time on the host, under an exclusive `flock` on `/run/scada/check.lock` with a wait of 60 s, after which a child is not started and CF-1012 says "another check is running". The validation child ends before the check children start. The check's codes are named: CF/CW-650 to 699 of the protocol's annex and 641 to 649 of the framework. The expanded file reaches the check as descriptor 3 on a file of mode 0400. `/run/scada` is made at boot by tmpfiles and, if missing, by `scada-conf` as root; a test build takes a lock of its own, and a release `scada-conf` run by a caller that is not root refuses once, before any check. `check/` is mode 2750, root, group `scada-check`, with a file of its own per check (`<process>.<boot id>.<pid>.<n>.json`), removed however the check ends; under the host lock the files of runs that are gone are removed before each check, and `scada-conf --recover` empties `check/` at boot. A CF-1012 for a check that started points to its standard error in the log. The trace of a check mode's system calls in test 22 belongs to the driver's check mode. No program built with a sanitizer runs as a check child; the sanitizer builds test stage 7 with a checker built without one. CF-1012 and CW-1013 stand at `system.yaml` 1:1. Agreed with #104 (the check mode, slice 8a-4) and ruled by the lead on #102, slice 102c-4 (D-203). **Migration:** no tree, key, default, code or file format changes. No check mode wrote output before 0.12: the first is #104's, which follows this text. `check/` and `/run/scada/check.lock` are new; no unit has either before #102. |
| 0.13 | 2026-12-01 | At most 16 health rules may apply to one point (1.3, 4.9; new code CF-617), ruled by the product owner on 2026-12-01: without it, a valid tree could make a driver's compile of its health rules need about 200 GB (65,536 rules over 65,536 points, #104's figures). 4.9 states what counts toward the 16: every point a rule's `applies_to` names, write-only points and the health point included, each once per rule; CF-617 stands once per device at the `applies_to` of the rule that is one too many, for the first point by name it takes past 16. From the systems re-check of #240 (13.1, D-203): an existing `/run/scada` must be root's with no group or other write, or `scada-conf` refuses before any check; a test build's lock is in `$XDG_RUNTIME_DIR` or a 0700 directory of the caller's, not a name in the temporary directory another user could make first; `check/` and the host lock are in one mount namespace. **Migration:** a tree in which more than 16 health rules apply to one point is refused from 0.13 on (CF-617); none is deployed, as no unit has a version store before #102. Validation now resolves every health rule's `applies_to` in full, under its work bound of 1,000,000,000 units (an implementation bound, D-120, D-204); 0.12 charged nothing for patterns over points the health point serves. A pattern is compared only with the points its literal prefix (the text before its first `*` or `?`) selects. So a tree that 0.12 accepted is refused from 0.13 on with CF-113 when its patterns, distinct within a device, whose literal prefix selects many of the device's points need more than that bound. A pattern starting with `*` or `?` selects them all, as does `ps1_*_alarm` on a device whose points all start with `ps1_`. That is roughly 400 such patterns on a device of 65,536 points (375 on the 65,535 points of D-204's test). The product owner chose this on 2026-12-01 (#102). That CF-113 reads `the pattern matching of health rules exceeds its limit of {limit} units`, where 0.12 read `the pattern matching of health rules' poll groups exceeds its limit of {limit} units`. No other key, default, code or file format changes. |
| 0.14 | 2026-12-01 | A second message form of CF-1012 (10, 13.1), `validation could not run: {reason}` at `system.yaml` 1:1, for a validation child that crashed, exceeded its limits or could not run, or whose output the parent refused; approved by the product owner on 2026-12-01 (#102, D-205). **Migration:** none. No tree, key, default, code or file format changes; only a report that 0.13 had no words for now has them. |
| 0.15 | 2026-12-02 | `staging/` is replaced whole through a new store entry, `staging.tmp/` (13.2): the new tree is written there with its final owner and modes, exchanged with `staging` in one step (`renameat2` `RENAME_EXCHANGE`), the store's root `fsync`ed, and the old tree removed, so a power cut leaves the old or the new staged tree, never none; `stage`, `scada-conf --recover` and every command's recovery remove a `staging.tmp/` they find (13, 13.2). Any error of stage 1 refuses the whole tree before a byte is copied, and a hard link is CF-101 with its own message, `{path} has more than one link`, only when staging (10, 13.2). Ruled by the lead on #102 (slice 102d, 2026-12-02) and approved by the product owner on 2026-12-02 (D-208). **Migration:** no tree, key, default, code or file format changes; validation never sees the new message. Store layout: `staging.tmp/` is a new name beside `staging/`; no unit has a version store yet (#102 builds the first), and a store from before 0.15 holds no such entry, so nothing on disk moves. A store on a file system without `RENAME_EXCHANGE` cannot be staged from 0.15 on (D-208 lists the supported ones). |
| 0.15 (erratum) | 2026-12-02 | 13.1's usage line of the check mode read `scada-drv-<protocol> --check <expanded-file>`; the check child reads its expanded file on descriptor 3 and the check mode refuses a path argument, as the text below the line already said. The line now names descriptor 3. An erratum found by the #104 committee (slice 8a-4): no behaviour change and no version bump. Migration: none. |
| 0.16 | 2026-12-03 | The boot oneshots of #102's slice 102e: the switch back at boot of a version `scada-tagd` refused, whatever `apply.json` holds (ruled by the product owner, 2026-12-02), with the states `reverting_at_boot` and `switched_back`, the history entry `switch_back` carrying the `boot_id` (once per boot), its order of writes, who finishes it and a power-cut row for each write (13.5, 13.2, 13.4, 13.6); a `format_version` per record kind, 2 only for a record that uses the new states or entry (13.2); the uid and format automatic commits moved from `--recover` to `--observe`, with an explicit flag past "nothing to commit", the uid check as a lookup of every process's uid with 12.2's checks instead of a rebuild, and a refused automatic commit leaving `active` (13, 13.2, 13.3); the first-start tree in `/usr/share/scada/initial-tree/` (13.5); the exit statuses of both oneshots, statuses 2 to 5 of `--observe` not restarted, each logged with a `MESSAGE_ID` (13, 13.1); the units' hardening and their one-namespace note (13, D-203). The lead's ruling and the committee's review of PR 269 (2026-12-03): `rechecked.tmp/`, a copy of the active tree that an automatic commit validates, with the modes of `staging.tmp/`, made and removed under the store lock (13.2, 13.1, a power-cut row); the first non-zero status of `--observe` ends it, so 3 and 5 skip the automatic commits (13); the finisher of a switch back at boot writes the `boot_id` `reverting_at_boot` records and does not look for a generation again, and its own failed append moves nothing (13.5); power-cut rows for a cut before `reverting_at_boot` reaches the disk and during the write-back of status 5; a cascade waits for the next boot; a NOTICE with its own `MESSAGE_ID` for each automatic commit; `--observe`'s start timeout covers an automatic commit, with `RestartSec=5s`, and `--recover` is not restarted; `CAP_DAC_READ_SEARCH` dropped as covered by `CAP_DAC_OVERRIDE`. Ruled by the lead on #102, 2026-12-03. The product owner's answers of 2026-12-03: a failed history append at the switch back at boot moves nothing (`--observe` exits 5); retention always keeps the newest `applied` or `late` version (13.2); no stand-in target before `scada-tagd` reports, so 102e and 102g reach a unit together. **Migration:** no tree changes: no key, default, code or `config_hash` changes. Store: `apply.json` may hold two new states and `history` a new entry kind, each written in record version 2; every other record stays version 1, so a store without a switch back at boot reads as before. **Once a `switch_back` line is written, a build from before 0.16 refuses the whole history file**: after a software rollback it can neither commit nor recover until that line has rotated out of `history.1`, more than 4 MiB of entries later (an `apply.json` in a version-2 state locks it out the same way until the next result is written). `rechecked.tmp/` is a new transient entry of the store's root; nothing on disk moves. Retention keeps one version more than before when the newest `applied` or `late` version is older than the newest `conf.keep_versions`. No unit has a store yet before #102 ships, so nothing on disk moves. Expanded file: unchanged. Units: the oneshots' units are new (102e). |
| 0.16 (erratum) | 2026-12-03 | 13.5 R2 said a reload "applies what it can live", which read as a partial apply; it now says all or nothing, as driver interface contract 12 rules ("A refusal leaves the running configuration in force"), and names DI 12's table for what changes without a restart. From the review of #104's reload. No behaviour changes. **Migration:** none. |
| 0.16 (erratum) | 2026-12-03 | The switch back at boot (13.5): its checks (no generation of the refused version, with the tag library's own reader; the target exists under `versions/`) run under the store lock before step 1, and a failed check writes nothing (a missing target is no target, exit 3); once step 1 is written, steps 2 to 4 complete, as a finisher's do, unless the history append fails. Step 3 no longer checks again. This resolves 13.5's order against its own finisher rule. At most one switch back per boot, whichever version (13.5), and 13.2's sentence reads "at most once per boot". From the review of PR 270, ruled by the lead. No change to any record or file. **Migration:** none. |
| 0.17 | 2026-12-04 | A switch back at boot skips every version refused at boot before: the target is the newest `applied` or `late` version that no `switch_back` entry names as refused, so a cascade cannot alternate between two versions (13.5). No later result can make a refused version a target again, since a version has one result entry and a rollback is a new version. Retention keeps the target a switch back of the active version would go to, which may be older than the newest `applied` or `late` version (13.2). History rotation never makes a refused version a target again, since its result is older than the `switch_back` naming it and rotation drops the oldest entries first (13.2). Approved by the product owner on 2026-12-03 (#102). **Migration:** no tree, record or file format changes. Retention may keep a different version from 0.16's: the target of the active version instead of the newest `applied` or `late` one. After a software rollback from a 0.17 build to a 0.16 build, a switch back at boot can exit 3 where 0.16 would have switched back, because 0.17's retention may have removed the refused version 0.16 would aim for. An operator who has fixed the fault behind a refusal restores that tree by a rollback (`scadactl config rollback`), which makes a new version and so a new target. |
| 0.18 | 2026-12-04 | `scadactl config rollback` validates the tree it restores through stage 7 from a copy in `rechecked.tmp/`, as an automatic commit does: `rechecked.tmp/` is now a copy of a stored tree that an automatic commit or a rollback validates, read from `versions/<n>/tree` by descriptor under the store lock, with the same rules, modes and lifecycle, and the same power-cut row (13.2, 13.1, 13.4). The review of PR 279 (ruled by the lead): `rechecked.tmp/` is removed once its copy is in `<n>.tmp`, before `active` moves, for an automatic commit too, so the power-cut row's "`active` on the version it was" holds; a version that cannot be opened for another reason than its absence is a failure of the store, not a refusal. From #102's slice 102f (D-225). Approved by the product owner on 2026-12-04 (#102). No change to any record or file. **Migration:** none. |
| 0.19 | 2026-12-06 | The pair `config_id` and `config_state` (13.5, #289): the writer rule (a `config_id` that changes goes through 0: 0, the state, then the new id; a state alone for the id already written is written alone; a failed write ends the change) and the reader rule of `scada-conf` (`config_id`, `config_state`, `config_id` again; the pair counts only with equal non-zero ids of equal `change_count`; a state with no id is never paired with any id; at most 3 passes, then "not yet"). R1 no longer gives an order of its own; R2 and R3 cite the rules. Driver interface contract 0.10 states the driver's side. Approved by the product owner on 2026-12-06 (#289). **Migration:** none (the code already implements it: the drivers in PR 290, `scada-tagd` and `scada-conf` in PR 288). |
| 0.19 (erratum) | 2026-12-07 | 13.5 said `scada-tagd` "is started with the tag set path `/var/lib/scada/conf/active/tag-set.json` (its unit passes it, #105)". It now says that `scada-tagd` reads that file through the directory of the version `active` names, opened once, as the same paragraph asks of every service, and that its unit passes the store directory (`--store`), not `--tag-set`, which is for hand use and tests (D-227). Ruled by the lead on #102 (slice 102g-1): editorial, no behaviour change and no version bump. **Migration:** none. |
| 0.19 (erratum) | 2026-12-07 | CF-650 (A.6) named `max_registers`, `max_bits` and the ranges; it now names `max_gap` too, and a `parts` value whose registers one request cannot read, which A.4 already implies: a multi-register value is always atomic, so its parts are read in one request, and a gap between them is bridged only within `max_gap` (with `gap_policy: illegal`, none). The message may name the point. Ruled by the lead on #105 as an erratum (wording only, no version bump; D-242). No implemented behaviour changes: no protocol bound `parts` before the Modbus `configure` (#105). |
| 0.20 | 2026-12-08 | The default `padding` of a Modbus `string` address (A.2): without `padding`, the NUL bytes at the end of the text are stripped, as with `padding: nul`; `padding: space` strips the spaces at the end only. Before, A.2 said only that `padding` (`nul`, `space`) is stripped, so a string without the key kept its trailing NULs, which an HMI shows and which break string comparisons (the SCADA review of PR 328). A `bytes` value is never stripped. Approved by the product owner on 2026-12-08 (#105; D-256). **Migration:** none: the Modbus driver refused every `string` address before this version (CF-641, D-242), so no configuration in use changes. |
| 0.21 | 2026-12-08 | A generated tag `sys.proc.<process>.regions_refused` (12.5), UINT64, for every process of 12.2 and every driver process (its 8th process signal, driver interface contract 0.17, 11.1): the regions of other processes the process could not map at their latest look (tag database 3.3, `refused_now` of 2.2), so that a process that reads another as down because it cannot map its region is seen. Ruled by the product owner on 2026-12-08 ([#308](https://github.com/Malekkz/MBox/issues/308#issuecomment-7522489381): a refused region counts as down; each process publishes its refusal state as a system tag and logs when it rises; D-271). Also (D-271, ruled by the product owner on 2026-12-09, option A on #308): a third automatic commit of `scada-conf --observe` (13, step 3), for changed generated tags, origin `generated`, gated by the new per-version record `validator` (13.2), the validation child's file identity; its refusal is status 4 with an ERROR of its own `MESSAGE_ID`. **Migration:** no file changes: the tag is generated. Every tag set gains one tag per process, so every `config_hash` changes. The versions in the store have no `validator` record, so the first start after the upgrade validates the active tree with this build, finds the new tags and commits it again (origin `generated`). The drivers, which refuse a tag set without their tag (driver interface contract 11.1, D-146), start once that commit's generation change is applied. No manual commit is needed, and none could be made: a manual commit of the active tree is refused (D-210). That first start takes longer, by the validation: 9 s for a tree at the 65,536-point limit and about 90 s for the largest tree accepted (release build; D-271). The product owner ruled that start outside reference 15.2's 60 s target. Every later start skips the validation. `meta.json` stays format 1, and a build from before 0.21 reads every version, `validator` aside. |
| 0.22 | 2026-12-09 | No write limit on local I/O (Annex B.2, CF-623): a writable point of an `io` channel refuses `write_limits`, and `storage: nvm`, which gives it the default limits of 7.2; an input point is not affected. After a crash, the stop step (B.4) could not write a limited output without the budget `scada-io` kept, so it would keep its pre-crash level while every other output goes to its safe level. Ruled by the product owner on 2026-12-09 (#287; D-275). **Migration:** a configuration that gives a writable point of an `io` channel `write_limits` or `storage: nvm` is refused at validation (CF-623); give it `storage: volatile` and no `write_limits`. No `io` driver ran before #107, so no running configuration changes, and every other protocol is unchanged. Until this version, the stop step of `libscada-driver` skipped a limited local output and logged it (D-274). |
| 0.23 | 2026-12-13 | The stop budget of a channel (4.11; D-286; driver interface contract 0.21, 10): 2 s, plus each unit's longest write list of more than one step, plus the channel's longest single write, each at most the 60 s lifetime of an order. A channel whose stop budget exceeds 62 s is refused, CF-645 from the shared driver framework (the check mode, 13.1 step 7), naming the channel, the parts and the budget. Ruled by the product owner on 2026-12-13 (#105), and amended the same day to count single writes once per channel, so that an orderly shutdown, its fail-safe writes included, ends within the driver unit's 65 s stop time. **Migration:** a configuration with such a channel, accepted under 0.22, is refused from 0.23; lower `write_timeout` on its devices or split the channel. Only lists of several writes can reach it: a Modbus channel is never refused, and before #105's slice f-2 no Modbus output was written, so no running write changes. |
| 0.23 (editorial) | 2026-12-14 | `max_age` (4.7): a note on how long a common failure of many units on one line or connection takes to show COMM_FAIL, and the site guidance of D-138 (#382, D-290). No rule, key, default or code changes. |
| 0.24 | 2026-12-14 | The unit ids of an `rtu_over_tcp` channel (A.1): 1 to 247 for a device, and for a point's and a read range's `unit_id`, as on `rtu`; before, 0 to 255. Its frames reach a serial bus behind the gateway, where unit 0 is a broadcast that no device answers and 248 to 255 are reserved. Ruled by the product owner on 2026-12-14 (#106, item (a); D-288); driver interface contract 0.24 states the same in its annex A. The Modbus driver's check mode refuses such a unit id with CF-641, and its encoder never sends one in RTU framing. **Migration:** a tree with an `rtu_over_tcp` device, point or read range of unit 0 or 248 to 255, accepted under 0.23, is refused from 0.24; give the device the unit id its gateway serves on the bus, from 1 to 247. No such channel has ever run: the driver did not run `rtu_over_tcp` before #106 (D-244). The test corpus tree `s3-valid-inverters-behind-one-gateway` moves its gateway from unit 255 to 247, and its point read from unit 254 to 246. |
| 0.25 | 2026-12-19 | A generated tag `sys.proc.tagd.foreign_layout_processes` (12.5), UINT64, owned by `tagd`: the processes left attached to a generation of another layout version, counted as (generation, process) pairs (tag database 2.9, 11.3). Approved by the product owner on 2026-12-19 ([#234](https://github.com/Malekkz/MBox/issues/234), D-304). **Migration:** no file changes: the tag is generated. Every tag set gains this one tag, so every `config_hash` changes. As with 0.21 (D-271), the first start after the upgrade validates the active tree in `scada-conf --observe` (the unit `scada-conf-observe.service`, `TimeoutStartSec=1060s`), finds the new tag and commits the tree again (origin `generated`); no manual commit is needed. That commit causes one generation change at that first start, after `scada-tagd` started on the tag set without the tag; drivers keep their unaltered connections across it (D-226). That first start takes longer, by the validation: 9 s for a tree at the 65,536-point limit and about 90 s for the largest tree accepted, outside reference 15.2's 60 s target, as the product owner ruled for 0.21 (D-271). A rollback to a build before 0.25 commits the tree again without the tag, the same way; `scada-tagd` of this build accepts a tag set without it and writes nothing then. `meta.json` stays format 1. |
| 0.26 | 2026-12-19 | 0.25 is held by #234. The `io` protocol (Annex B), for `scada-io` (#107; D-305, D-307, D-308): B.1 names the level of an output line that no process drives, per binding (`gpio`: the controller's and the board's for a released line, which the kernel releases at a process's death and on which it promises no level; `iio`: no outputs in phase 2; `simulator`: the level last written or set by the test). B.2: an input cannot read back an output's own line (CF-662), so read-back uses a separate feedback line; a point requested as an output that no output targets is refused, **CF-663**, since it would have no safe state, `on_shutdown` or `on_control_loss`. B.3: the `profile` keys of each type in full, their ranges, the line kinds each takes, and **CF-665** for a profile B.3 does not allow. B.1 and B.5: a channel with `backend: simulator` gives **CW-664** at validation, and `scada-io` logs a WARNING at every start (driver interface contract 0.29, 11.3). All three codes are given by the `io` `configure` at stage 7 (D-123). **Migration:** trees with `io` channels have been accepted at validation since PR 185 (slice 7e-1 of #100), so a stored version, the active one included, may hold a line CF-663 refuses or a profile CF-665 refuses. No released build has run `scada-io` yet, so in practice such a stored tree has never driven a line. Both are codes of the `io` `configure` at stage 7, which the check after an upgrade does not run (D-271 validates stages 1 to 6 again, through `validate_only_in_child` with no stage 7), so `--observe` accepts such a version (D-308). It is found instead: by `scada-io`, whose load of that file is a refusal (driver interface contract 10: `config_state` 2, no channel run, every line released, and `scada-conf` reports the apply `failed`, 13.6); by the stop step, whose compile of the same file gives `io-safe-not-loaded`; and by the next commit, whose stage 7 refuses the tree. That includes `--observe`'s own automatic commit: when an upgrade also changes the generated tags (D-271; for example configuration schemas 0.25), that commit runs stage 7 and is refused, `--observe` exits 4 with its own ERROR, and the active version stays as it is. **Action:** give each such line an output or make it an input, correct each such profile, and commit the corrected tree with `scadactl config commit` before installing a `scada-io`. A tree with a simulator channel stays valid and now carries CW-664. No other protocol, key default or `config_hash` changes. |
| 0.26.1 (erratum) | 2026-12-19 | B.1 and test 20 already required a chip named by number (`gpiochipN`) to be refused, but B.5 gave no code for it. B.5 now has **CF-666**, `channel {name}: chip {chip}: name the chip by its label, not by number or path`, given by the `io` `configure` at stage 7, as CF-663 and CF-665 are (D-123; #107, D-308). Only the code is added; the rule is unchanged. Two more errata in B.3 (the review of PR 473): the mapping onto `[min, max]` is now written as `r(x)`, with a second form for ends of opposite signs, since `min + (max - min) * x` is not finite for ends such as -1.7e308 and 1.7e308; and `sine` is no longer said to give the same bits on every platform, since `sin` is the C library's. B.1's "not by its label" covers a `/dev/` path as well as a number, and CF-666 refuses both. **Migration:** as for CF-663 in 0.26: a stored tree whose `gpio` channel names its chip by number or path is accepted by the check after an upgrade (stages 1 to 6), and is refused by `scada-io`'s load, by the stop step's compile and by the next commit. No released build has run `scada-io`. **Action:** name each such chip by its label, as the kernel reports it, and commit the tree before installing a `scada-io`. No other key, default or `config_hash` changes. |
| 0.27 | 2026-12-21 | Ruled by the product owner on 2026-12-21 (#107: option A, https://github.com/Malekkz/MBox/issues/107#issuecomment-7904933459; the cap at 100 ms, https://github.com/Malekkz/MBox/issues/107#issuecomment-7916054456; D-317). `scada-io`'s scan period is computed at validation, not fixed. 9.1 and 13.3: `io`'s `process_settings` gain `scan_period`, written in the canonical text `<n>ms`, 10 ms to 100 ms, and in no other process's file. Its value is min(the shortest period of the tree's tasks, 100 ms). The three default tasks count when there is no `tasks.yaml`. A task with no program counts, and several tasks with the shortest period give that period. With no task at all, it is 10 ms. The loader accepts only the form `[1-9][0-9]*ms` and refuses a value that overflows, never wrapping it. It refuses an `io` file without the key or with a value outside 10 ms to 100 ms, and any other process's file with the key. At a start, no channel runs: `config_state` 2, the apply `failed`, no exit. At a reload, the running configuration stays in force, with its scan and lines. A change of the shortest period alone keeps `config_hash` and reaches `scada-io` as a reload, which re-times the scan live at a cycle boundary: no channel ends, no line moves and nothing is written (driver interface 0.31, 12 and 13.1). Test 24. **Migration:** the expanded format stays 1. A stored version's `io` file has no `scan_period`, so `scada-io`'s load refuses it, and the check after an upgrade (stages 1 to 6, D-271) does not find this. No released build has run `scada-io`. The files of protocol drivers do not change, and neither does any key, default, tag or `config_hash`. Any later commit writes the key, the automatic commit that `--observe` makes for a change of the generated tags included (D-271). A protocol driver's file that carries the key is refused, so a downgrade that mixes builds is caught at the load and never runs a file the build does not know. **Action:** commit the tree again with `scadactl config commit` before installing a `scada-io`. The new version's `io` file then carries `scan_period`. |
| 0.28 | 2026-12-22 | Ruled by the committee at the product owner's request (#452, option A2, D-321). 13.5: `scada-tagd` reports readiness while it waits for a usable version (no `active`, a store whose `active` or version cannot be read, or a `tag-set.json` that cannot be read), with the reason as its status, and waits in-process, so that the one restart limit of every service unit (reference 14.4) is never reached by a wait; before, with no `active` it reported none and its start timeout restarted it about every 91 s, and an unreadable store or tag set did the same. Its two records of a wait that keeps failing, a WARNING every 10 min and a NOTICE at its end, are listed with their `MESSAGE_ID`s. `--observe` records `incomplete`, not `failed`, after a boot whose `scada-tagd` cannot read the store or tag set. The ruling named the tag database contract; the text it changes is this section's (D-321). **Migration:** none. No key, default, file format, record format or `config_hash` changes. A reader of `scada-tagd`'s readiness, `--observe` the only one, already starts its 30 s at it. |
| 0.29 | 2026-12-23 | Ruled by the committee at the product owner's request (#521, option A, https://github.com/Malekkz/MBox/issues/521#issuecomment-7989478668; D-341). D-122 put CW-606 and CW-608 in the check mode at stage 7, and 13.1's line form did not allow them there, so no check gave them. 13.1: a check may also write exactly `CW-606` and `CW-608`, as warnings only; `CF-606`, `CF-608` and any other code outside 641 to 699 still make the run CF-1012. 1.4: the stage-7 row lists both. 10.6: both rows say how each is counted, and CW-608 counts the line alone, no longer "and the pacing", which is CW-606's. **Migration:** no tree changes, and no key, default, file format, `config_hash` or error changes. A check may now also write these two warnings, which never block a commit (X-13), so a tree whose poll groups its pacing or its serial line cannot serve is now accepted with CW-606 or CW-608 where it was accepted with none. |
| 0.29 (erratum) | 2026-12-24 | Editorial, no version bump and no change of behaviour (#136, the lead's errata of 2026-12-24): the header's "Agrees with" cites tag database contract 2.10 and driver interface contract 0.36, the versions in force, where it cited 1.2 and 0.7; the sections cited are unchanged, and the points still open between this contract and the driver interface contract are those listed on #136. Section 3's row of `limits.max_devices_per_channel` names CF-605, the code section 10.6 gives and validation uses (D-123), where it named CF-1002, which counts the devices and channels of the unit. 13.5 cites D-27 for `/etc/scada/tag-set.json`, where it cited D-26, which does not name that file. **Migration:** none. |
| 0.30 | 2026-12-25 | Ruled by the committee under the product owner's delegation (#136 batch 1, c55.2, https://github.com/Malekkz/MBox/issues/136#issuecomment-8047669101; #565, D-363). 4.7: `write_limits.max_per_day` is 0 to 100,000, refused above with CF-204 at stage 3, where the row gave no range; `scada-conf` had refused a value above 100,000 at stage 5 since D-127 (the interim cap), and the driver framework's compile with CF-641. **Migration:** no tree that validated before changes: a value above 100,000 was already refused. The refusal moves from stage 5 to stage 3, so a tree with such a value no longer reaches stages 4 to 7 and reports only that error and others of stages 1 to 3. |
| 0.31 | 2026-12-25 | Ruled by the committee under the product owner's delegation (#136 batch 1, c69, https://github.com/Malekkz/MBox/issues/136#issuecomment-8047669101; #565, D-363). 4.7 and A.5: `invert` and an explicit write encoding (`value`, `values`, `on` and `off`, `mask`) exclude each other; an output whose target has both is CF-646, the driver framework's code (driver interface contract 0.41, 17.1), given at stage 7. **Migration:** a tree with the combination was accepted and wrote the encoding as written; it is now refused at stage 7. Offline validation, which does not run stage 7, does not report it, as for every other stage-7 code. |
| 0.32 | 2026-12-25 | Ruled by the committee under the product owner's delegation (#136 batch 1, c47.6; the clarification https://github.com/Malekkz/MBox/issues/136#issuecomment-8058602198; #565, D-365). 10: CW-712 is retired and kept reserved. A switching output with `interlocks: []`, or with the map form and both lists empty, gets no diagnostic: the empty list is the decision ruling O-21 asks for. A switching output without `interlocks` is still refused with CF-711 (O-21 unchanged). **Migration:** CW-712 is no longer emitted; no tree that was accepted is refused, and none that was refused is accepted. A tree's warnings, and their count in `scadactl config validate` and the commit question, drop by one for each output with an empty interlock list. |
| 0.33 | 2026-12-25 | Ruled by the committee under the product owner's delegation (#136 batch 2, C-23 option B and C-22 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-371). 5.6: the quoting advice ("Quoting in YAML") and CW-530, a stage 3 warning for every scalar typed as an expression that a YAML comment ended, interlock `condition` above all; the misreadings and CW-531, a stage 5 warning for a subtraction written with no space, or a literal word as written, whose text names an existing tag. 10.5: the two rows. **Migration:** none. Both are warnings: every tree that validated still validates, and the same tree is committed; a tree with such an expression now reports the warning. Erratum, with no change of behaviour: the header's "Agrees with" cites tag database contract 2.11 (D-369), not 2.10. |
| 0.34 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 2, c64 option A and c10.O4 option B, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-373). 9.2 and 10.9: CF-917, at stage 5, for an output whose `task` is not the task of the program that drives it, at that `task`; it replaces the interim CF-1011 of stage 6 (D-163), which stays as a guard. 7.3 and 10.3: one interlock given twice is CF-303 alone, no longer CF-302 for its tag as well; an interlock with the name of another tag is still CF-302. **Migration:** no tree changes from accepted to refused or back. A tree whose output is driven from another task than its `task` was refused with CF-1011 at stage 6 and is now refused with CF-917 at stage 5, which offline validation also reports. A tree with an interlock given twice reports one error fewer. |
| 0.35 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 2, c43.2 option A and c61.3 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-374). A.4 and 10.6: a `no_read` range read by a point or an identity check is CF-610 at stage 5, as the framework's planner refuses it at stage 7 (CF-641, kept); writing it is allowed. 9.1: what falls to the default task `normal` (a virtual tag or interlock without `task`, an internal tag without `task` that no program writes, an output without `task` that no program drives) needs it; without it each is CF-310 at its name, at stage 5. **Migration:** no tree changes from accepted to refused or back. A read of a `no_read` range was refused at stage 7 or at the driver's start (CF-641) and is now refused at stage 5 (CF-610), which offline validation also reports; an internal tag or output without the default task was refused at stage 6 (CF-1011) and is now refused at stage 5 (CF-310). |
| 0.36 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 1, c44.T4, c47.5 and c71, https://github.com/Malekkz/MBox/issues/136#issuecomment-8047669101; #565, D-367), with driver interface contract 0.47. 7.2 and 7.4: the `scada-io` defaults `on_shutdown: safe` and `on_control_loss: { action: safe, after: 0s }` are for a `single`, `double` or `setpoint` output; a `step`, `pulse` or `trigger` defaults to `hold` in every fail-safe key on every protocol, and a dangerous target holds by default. 7.2: the dangerous-output rule is reworded so that it gives no default `safe_state`, which stays required (CF-710). New **CW-725** for a `step`, `pulse` or `trigger` on `scada-io` that leaves out `on_shutdown` or `on_control_loss`. 7.2 and 7.4 (c71): `on_generation_change: safe` holds while the restart runs and goes safe once it exceeds its limit, as `hold` does (driver interface contract 8.13.2). **Migration:** the behaviour of `scada-conf` and the drivers does not change; the contract now says what they do. Silent change against the former text: it gave a `step`, `pulse` or `trigger` on `scada-io` the default `safe`, under which CF-719 refused one without these keys; `scada-conf` has defaulted them to `hold` since D-124, so such an output holds on shutdown and on control loss. CW-725 names each one where a key is left out; writing `on_shutdown: hold` and `on_control_loss: { action: hold }` silences it. No tree that this software accepted is refused. |
| 0.37 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 2, c35.25, c35.26 and c35.27, option B each, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-377). 5.1 and 5.2: a manual STRING tag without `retain` is not retained; CF-507 is at `retain: true` only. 6: `default_policy` logs a STRING tag `on_change` whatever its mode, with its other settings (`interval` as the least time between two samples); a STRING tag that names a `periodic` or `both` policy, or gives such a mode, stays CF-803. 8 and 10.8: CF-815 also covers `deviation` and `rate_of_change` on a BOOL tag. Migration: c35.25 and c35.26, no valid tree changes (a manual STRING tag without `retain`, and a STRING tag without `logging` under a periodic or `both` default policy, were refused and are now accepted); c35.27, a valid tree with a `deviation` or `rate_of_change` alarm on a BOOL tag is now refused with CF-815 at stage 5. |
| 0.38 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 1, c8.1, https://github.com/Malekkz/MBox/issues/136#issuecomment-8047669101; #565, D-366). 10.6: **CW-609**, a device that no request can probe without reading a `side_effect` or `exclusive` range, given by the framework at stage 7 with CW-606 and CW-608; 13.1 accepts it from a check (as a warning only; `CF-609` is CF-1012). **Migration:** a file with such a device, accepted without a word before, now gets CW-609 at stage 7; it stays valid. The device's behaviour once demoted changes with driver interface contract 7.4 (it is no longer probed by a poll cycle that reads its side-effect range). No key or default changes. |
| 0.39 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 2, c58.3 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-378). 5.2, 10.5 and 14 (test 10): new **CW-511** for a `retain_max_age` on a unit without a time source (`time.sync.mode: none`), where every value with a bound restores BAD after a power cut or a reboot because the age of a value from another boot is unknown; a restart of a service within one boot is judged by CLOCK_BOOTTIME and is not affected (tag database contract 3, 12). The batch 2 ruling's "after each restart" is corrected here (SCADA review of PR 605). It is given at each such key, beside CW-510, which is unchanged. **Migration:** no tree that was accepted is refused, and none that was refused is accepted. A tree with `time.sync.mode: none` has one more warning for each `retain_max_age`, and their count in `scadactl config validate` and the commit question grows by as many. |
| 0.40 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 2, C-4 option A and C-6 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-379). 2.2, 6 and 8: a `deadband` is at least 0, as a number or a percentage; a negative one is CF-204 at stage 3, for a logging deadband and for an alarm's hysteresis. 7: `auto_deadband` is at least 0 as well (D-379 extends the ruling to every deadband). 4.4: a template parameter takes an optional `description`. Migration: a valid tree with a negative `deadband` (number or percentage) or a negative `auto_deadband` is now refused with CF-204 at stage 3; give 0 or a positive value. A parameter with `description`, CF-201 before, is now accepted; no valid tree changes for it. |
| 0.41 | 2026-12-26 | 0.39 and 0.40 are other changes'. Ruled by the committee under the product owner's delegation, for 107-c2b-3 (#107; D-355). At a coordinated restart `scada-io` reads the new version's file within 500 ms to know which outputs end (driver interface contract 13.5); a file too large for that sends every output to its `on_shutdown`, although nothing is wrong with it. B.5: CF-667 refuses an `io` file with an output and more than 18,000 points, and CW-668 warns of one from 3,500 points. 18,000 is where the p99 of the read reaches the bound on the slowest machine measured, and 3,500 is below a fifth of the bound on every one (D-355). Both are provisional upper limits until the target board is measured (#41): they may then be raised with a minor version; a board slower than those measured would lower them, so it is measured before outputs go to hardware. A file without an output has no such limit. Test 20. **Migration:** no key, default, file format or `config_hash` changes. An `io` file with an output and more than 18,000 points is now refused, by validation and by `scada-io`; no tree of the corpus and no reference tree has as many. No installed `scada-io` serves outputs yet. |
| 0.42 | 2026-12-26 | With driver interface contract DI-R2 (#136 batch 2, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-370), so that the two contracts never disagree. 4.6 `lost_after_timeouts`: the word-for-word quote of DI 7.3 follows its new text (a probe's answer never empties the run; the eligible units leave out a device whose identity check is pending; with none eligible the run's length alone decides; D-10, D-15, c34.3). 4.6 `retries`: what is retried (D-12). 4.6 `backoff`: a re-demotion after a probe's recovery doubles it (c12.5). 4.9: `decreases` fires on a counter's wrap (c36.1). 10.6 CW-606: a lower-priority group may be starved too (c80). **Migration:** text aligned to DI-R2; no behaviour change. No key, default or `config_hash` changes. |
| 0.43 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 2, c17.1 option B, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-381). A.1: `baud` is one of Linux's standard terminal rates from 300 to 4,000,000 bit/s, listed; another rate within that range is CF-205 at stage 3 (the ruling's "as CF-204" read as the existing stage-3 schema refusal; CF-205 is the code for a value outside an enumerated set). The Modbus `configure` refuses it too (CF-641, `baud {rate} is not a standard terminal rate (CS A.1)`), so check mode agrees. **Migration:** a tree with a `baud` within 300 to 4,000,000 that is not a standard rate (250,000, say), accepted before, is now refused at stage 3. Such a channel could never connect: the transport refused the rate at connect (D-141). No other tree changes. |
| 0.44 | 2026-12-26 | Text aligned to driver interface 0.50, 7.1 (#136 batch 2, D-17 option B; #591; D-372); no other change. 4.11: on `rtu_over_tcp` the rest of an answer after its first byte has the `timeout`, or the write's, when that is longer than the frame time plus the margin. **Migration:** CF-645's stop budget now counts, on `rtu_over_tcp`, each write step's time-out a second time (driver interface 0.50), so a channel near 62 s may now be refused; no key, default or `config_hash` changes. The behaviour and its effect on command results are driver interface 0.50's. |
| 0.45 | 2026-12-26 | #591 c75 (#136 batch 2, D-387): B.1 `chip` and B.2 `line`, when a name, hold at most 31 bytes, the kernel's GPIO name field less its NUL, counted in bytes; a longer one could never match and fails the channel's open (D-345). B.5 gains **CF-669**, `channel {name}: {chip\|line} {value} is longer than 31 bytes`, given by the `io` `configure` at stage 7 as CF-662 to CF-668 are (D-123); test 20 names it. The ruling's placeholder number CF-667 was taken by 0.41. **Migration:** as for CF-666 in 0.26.1: a stored tree with such a name is accepted by the check after an upgrade (stages 1 to 6, D-271), and is refused by `scada-io`'s load, by the stop step's compile and by the next commit; `scada-io` already failed such a channel at open. **Action:** shorten each such chip label or line name to 31 bytes or fewer, as the kernel reports it, and commit the tree. No other key, default or `config_hash` changes. |
| 0.46 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 2, c24.11 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-388). Annex B: a template of `protocol: io` takes no `read`; it is CF-201 at stage 3, where it was accepted and ignored. **Migration:** a tree with `read:` on an `io` template is now refused at stage 3. Its `read` had no effect, so removing it changes nothing else. |
| 0.47 | 2026-12-26 | Ruled by the committee under the product owner's delegation (#136 batch 2, c10.O7 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-390). 6: a logging policy named `none` is CF-212 at its name, at stage 3. `logging: none` means "not logged", so a policy of that name could never be named by a tag. **Migration:** a tree with a policy named `none`, accepted before, is now refused at stage 3. Rename the policy; no tag could name it, so nothing else changes. |
| 0.48 | 2026-12-27 | Ruled by the committee under the product owner's delegation (#136 batch 2, c61.5 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-392). 3 and 10.10: new **CW-1017** at stage 6 for a `data_plane.processes` entry for a process the tree does not run (`io` without an `io` channel, `drv-<protocol>` without a channel of that protocol); such an entry has no effect. A name that is no process at all was and stays CF-212 at stage 3. **Migration:** no tree that was accepted is refused, and none that was refused is accepted. A tree with such an entry has one more warning per entry. |
| 0.49 | 2026-12-27 | Ruled by the committee under the product owner's delegation (#136 batch 2, c25.8 option B, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-391). 10.3: CF-311's text names what the pattern looks for: `matches no point` for a pattern of `applies_to`, which matches points, and `matches no tag` for an expression's pattern, as before. **Migration:** only the text of CF-311 at `applies_to` changes; no tree that was accepted is refused, and none that was refused is accepted. |
| 0.50 | 2026-12-27 | Ruled by the committee under the product owner's delegation (#136 batch 2, c29.21 option B, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-395). 5.6 and 10.5: `quality(x)`, `age(x)` and `is_good(x)` take a STRING tag, since they read its status and not its value; CF-522 no longer refuses them. A STRING tag's value, its `.quality` and `.age` attribute forms, a pattern over STRING tags, and any other function's argument stay CF-522, whose message now names the remedy (`; use quality({tag}), age({tag}) or is_good({tag})`). The evaluators of interlocks (`scada-cmd`) and of `suppress_when` (`scada-alarm`) read the status of a STRING tag named in the three, never its text (D-395). **Person review** (interlock conditions and `suppress_when` may use them). **Migration:** no tree that was accepted is refused. A tree that was refused only because it used one of the three forms on a STRING tag is now accepted. |
| 0.51 | 2026-12-27 | Ruled by the committee under the product owner's delegation (#136 batch 2, c21.2 option B, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; the SCADA reviewer's ruling on the code; #591, D-393). 4.7 and 10.5 CF-504: a written `value_type` other than `int64` on an enumeration or a double point is refused at stage 5, `{name}: value_type {type} cannot hold an enumeration; use int64` (or `a double point`); the existing `cannot hold {raw_type}` form is unchanged. The framework's compile refuses the same (CF-641, the backstop): it already did for an enumeration, and now does for a double point, which it accepted as UINT64 or FLOAT64 against 4.7 and 5.4. **Migration:** an enumeration with a `value_type` other than `int64` now fails at stage 5 where it failed at stage 7. A double point with `value_type: uint64` or `float64`, which both stages accepted against 4.7 and 5.4, is now refused at both; write `int64` or leave `value_type` out. Before updating, run the new release's `scadactl config validate` on the site's tree: each such point is CF-504 at its file and line. Unfixed, the driver that holds it (`scada-drv-modbus`, `scada-io`) refuses the configuration at its start (CF-641) and does not acquire. The tag becomes INT64, so the tag set and `config_hash` change, its retained value is not restored, and its history before holds the reinterpreted values; review the alarms, interlocks and displays that used it, whose positions now read 0 to 3 (DI 5.4). |
| 0.52 | 2026-12-27 | A bug fix against A.2, from the committee's table for #136 batch 2 c21.9 (P4, ruled by the SCADA reviewer; #591, D-398). 4.7: the derived value type of `epoch` and `datetime`, and of `mod10k` whatever its `count`, is `int64`, as A.2 ("converted to INT64 ns UTC") and the framework's compile already had it; scada-conf derived `float64`, so the tag set held a FLOAT64 tag that the driver's start refused (its tag-type check). **Migration:** a tree with an `epoch` or `datetime` point and no `value_type` validated, then failed at the driver's start; it now validates and runs, its tag INT64. A tree that writes `value_type: float64` on one is #136 c21.9 P5's. The same for `mod10k`: the compile derived UINT64 for one of `count: 4` (64 bits), scada-conf `int64`, so such a tree failed at the driver's start; both now derive `int64`, whatever its `count`. A `mod10k` that writes `value_type: uint64` or `int64` is accepted at both stages, as before (its range fits either; stage 5's range rule). |
| 0.53 | 2026-12-27 | Text aligned to driver interface 0.52, 7.3 (#136 batch 2, c8.4 option A; #591; D-375); no other change. 4.6 `lost_after_timeouts`: the word-for-word quote of DI 7.3 follows its new text (while no unit id is eligible, a probe's time-out adds to the run and a probe's answer empties it and counts for the `reconnect` back-off; while some unit id is eligible a probe does neither, as before). **Migration:** none for a tree: no key, default or `config_hash` changes. The behaviour and its effect on a `tcp` channel whose every unit is demoted are driver interface 0.52's. |
| 0.54 | 2026-12-27 | Ruled by the committee under the product owner's delegation (#136 batch 2, c21.9 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365), pair by pair by the SCADA reviewer (#591, D-396). 4.7 gives the table of which value type holds which raw type. Stage 5 and the framework's compile now give the same answer for every pair without a scale. P1: a signed raw type (or its field) in `uint64` without a scale is refused at both. P2: a `uint64` raw (of 64 bits after its `field`) in `int64` without a scale is refused at both (`mod10k` is not one). P5: `epoch` and `datetime` are held by `int64` only. P3: an integer past 2^53 in `float64` is kept, as 4.7 says. **Migration:** stage 5 already refused P1 and P2, so a tree that validated is not changed by them; the compile now refuses them too (a file written by hand, or a protocol's check at stage 7). A point with `epoch` or `datetime` and `value_type: uint64` or `float64`, accepted before but BAD on every sample, is now refused at both stages (CF-504, CF-641); write `int64` or leave `value_type` out. |
| 0.55 | 2026-12-27 | Ruled by the committee under the product owner's delegation (#136 batch 2, c21.8 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-394). A.2 `field`: only an integer raw type takes one, `hi` is less than the type's width in bits, and every signed type is sign-extended (`int8` and `int64` were not named). 10.6 CF-603: stage 5 now bounds a field by the raw type's bits, where it bounded it by its registers (16 bits for `int8` and `uint8`), and refuses a field on a float or `bool` raw type (`a field takes an integer raw type, not {raw_type}`). The ruling's CF-204 is read as CF-603, the existing stage-5 refusal (the lead's reading). **Migration:** a `field` on `int8` or `uint8` with `hi` above 7, or a field on a float or `bool` raw type, now fails at stage 5 where it failed at stage 7 (CF-641). No tree changes between accepted and refused. |
| 0.56 | 2026-12-27 | Ruled by the committee under the product owner's delegation (#136 batch 2, c28.12 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365), with the SCADA reviewer's ruling on the range, the keys and whole cycles (#591, D-397). 5.6 and 10.5 CF-524: the window of `moving_avg`, `rate` and `totalise` in an alarm's `expr` and `suppress_when` is 1 s to 1 d inclusive, `{function}: the window of an alarm must be 1s to 1d`; interlocks and virtual tags keep the task-cycle rule. An alarm type's `per` (`rate_of_change`) is the unit of the rate, not a window, and is not covered; nor are `on_delay` and `off_delay`. 5.6 adds a requirement: a window that is not a whole number of cycles is applied as the next whole multiple of the evaluator's period, never shorter than written. **Migration:** an alarm expression with a window below 1 s or above 1 d, accepted before, is refused; write a window from 1 s to 1 d. |
| 0.57 | 2026-12-28 | Ruled by the committee on 107-e2's Q5 (SCADA; #107, D-305 amended). B.5 gains **CF-671**, an output whose target is a line of a `gpio` or `iio` channel or of a simulator channel with `scan: helper` (D-355), `channel {name}: output {output}: {reason}`, the reason naming which. It is given by the `io` `configure` in the check mode only (stage 7), at the output's target line, so that such a tree is not committed; test 20 names it. `scada-io`'s own compile does not refuse it: a tree that was active before runs that channel as not run (driver interface contract 11.3), with `driver-channel-not-run` and `io-outputs-not-served` at ERROR, and every other channel runs, where until now `scada-io` refused to start. **Migration:** a stored tree with such an output passes the check after an upgrade (stages 1 to 6) and is refused by the next commit (CF-671); `scada-io` started on it runs every other channel and leaves that channel's lines undriven, at the hardware's level, as before. No released build has run `scada-io` with such an output. **Action:** remove each output on a `gpio` or `iio` channel or on a channel with `scan: helper`, or move it to a simulator channel on the scan thread, and commit the tree. No other key, default or `config_hash` changes. |
| 0.58 | 2026-12-28 | A defect fix (#107, D-405, the SCADA reviewer's ruling of 2026-12-27): B.2 `filter` and `clamp` of an analog input were accepted and compiled, but neither backend applies them, so a point ran unfiltered and unclamped with no sign of it. B.5 gains **CF-670**, `point {name}: {filter\|clamp} is not applied in this version`, given by the `io` `configure` at stage 7 as CF-662 to CF-669 are (D-123), for a `filter` other than `0ms` (the default, which changes nothing) and for any `clamp`; test 20 names it. A bad value of either stays CF-641 alone. The code is lifted when the decode applies both keys (#107, 107-h3). **Migration:** a tree that sets either key goes from accepted to refused: a stored one is accepted by the check after an upgrade (stages 1 to 6, D-271), and is refused by `scada-io`'s load, by the stop step's compile and by the next commit. Nothing changes at run time for a tree that ran before, since the keys were never applied. **Action:** remove `filter` (or write `0ms`) and `clamp` from each such point and commit the tree. No other key, default or `config_hash` changes. |
| 0.59 | 2026-12-28 | Ruled by the committee (SCADA) on #664. **Review by a person: fail-safe output behaviour.** 4.7 said `invert` is applied on read and on write; on a point of an `io` channel it was accepted, and the output's write ignored it (DI 13.5 compiles high for `on` and low for `off`, and the safe level by the same rule), so an output with `invert: true` would be driven at the opposite of the level its safe state means. B.2 and B.5 gain **CF-672**, `{point}: invert is not used on scada-io lines; use active_low`, given by the `io` `configure` at stage 7 as CF-662 to CF-671 are (D-123), for `invert: true` on any point of an `io` channel, input or output, or on one of its `bits` (5.4); `invert: false`, the default, is accepted. A line's inversion is `active_low`, which the kernel applies to reads, writes, `at_start` and the stop step alike. A frame protocol's `invert` is unchanged (4.7, CF-646). B.3: the simulator applies `active_low` on reads and writes, `at_start` and the stop step included, as on gpio. Test 20 names it. D-363 is amended. **Migration:** a tree with `invert: true` on an `io` point goes from accepted to refused: a stored one is accepted by the check after an upgrade (stages 1 to 6, D-271), and refused by `scada-io`'s load, by the stop step's compile and by the next commit. Only the simulator served outputs before this version, so no hardware line was driven inverted. **Action:** replace `invert: true` with `active_low: true` in the point's `address`, and commit the tree. This keeps what an input reads: the framework applied `invert` on read (4.7), and `active_low` now inverts on every backend. On the simulator, `active_low` now inverts as on gpio (B.3); a simulator tree that set it before, where it had no effect, now reads and drives the opposite level. No other key, default or `config_hash` changes. |
| 0.60 | 2026-12-30 | #107 107-h3, part 2 (D-412; the SCADA and C++ reviews of the 107-h3 plan, relayed by the lead on 2026-12-28). **Review by a person: the conditioned value feeds interlocks and fail-safe conditions through other points' rules.** B.2: an analog input's `clamp` and `filter` are applied, in the framework's processing after the scale (driver interface 5.1 step 4): clamped to `[min, max]` (UNCERTAIN with OUT_OF_RANGE while the sample is clamped), then filtered by backward Euler, seeded by the first valid sample and again after a BAD one. B.5: **CF-670 is withdrawn**, and its number is not used again; test 20 names it no more. D-405 is amended. **Migration:** a tree that sets `filter` other than `0ms`, or `clamp`, on an analog input goes from refused (CF-670) to accepted, and its point is clamped and filtered. A tree accepted before is unchanged: it could set only `filter: 0ms`, which is no filter. **Action:** none. No other key, default or `config_hash` changes. |
| 0.61 | 2026-12-31 | Ruled by the committee under the product owner's delegation (#136 batch 2, D-6 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-384; driver interface contract 0.71). A.6: CF-650 also covers, at the plan, the points of a `side_effect` or `exclusive` range that one request cannot read and a value whose companions read two `side_effect` ranges, which the Modbus driver gave as CF-641. **Migration:** no tree changes from accepted to refused or back; such a tree's code at stage 7 is CF-650, not CF-641. **Action:** a tool or test that matched CF-641 for such a tree matches CF-650. |
| 0.62 | 2026-12-31 | Ruled by the committee on 107-e2's plan (#107, slice 107-e2a, D-414). CW-1015's file, `unit-limits.json`, gains `nofile`, the descriptors a unit allows (`LimitNOFILE`), beside `rtprio` and `memlock_bytes`: `scada-io`'s and every driver's unit set it. **Migration:** format 1 stays: the key is added, and a reader takes an absent key as a limit the unit does not set, so a file without `nofile` reads as before. No tree, key, default, code or `config_hash` changes. |
| 0.63 | 2026-12-26 | Ruled by the committee (SCADA) on the plan of #612 (D-380), with driver interface contract 0.73. 3: `control_attach_grace` says that the grace of an output also ends at the first AUTO request accepted for it. **Migration:** no key, range, default, file format or `config_hash` changes; the behaviour is the driver interface contract's (8.13.2). |
| 0.64 | 2026-12-31 | #107 107-g3d-2 (D-411; the committee's rulings on the 107-g3d plan, under the owner's delegation), with driver interface contract 0.74. **Review by a person: fail-safe output behaviour, shutdown and restart behaviour, command handling.** `scada-io` serves outputs on `gpio`. B.5: **CF-671** no longer covers an output on a `gpio` channel but with `scan: helper` or in a build without the `gpio` backend, whose reason is `the gpio backend is not in this build`; the reason `a gpio channel serves no outputs yet` goes. New **CW-673**, an output of a `gpio` channel with an explicit `every_cycle`. B.1: outputs are served on the scan thread only, so `scan: auto` needs a chip on the platform bus. B.2: a line is driven push-pull. Test 20 names them. No key, default, tag or `config_hash` changes. **Migration:** a tree refused before with CF-671 may be accepted now. A tree that was active before an upgrade with a `gpio` output, whose channel was not run, starts to drive its lines at `scada-io`'s first start, each by its `at_start`, with no new commit. **Before the upgrade**, check `at_start`, `safe_state`, `on_shutdown` and `active_low` of every `gpio` output of the active tree against the wiring, and correct or remove each that is not meant to be driven |
| 0.65 | 2027-01-01 | Ruled by the committee on the 107-e2b design (#107; D-415): C++ on D1, option (b). Stage 7: `scada-io --check` gives CW-1015 for a tree whose descriptors (the estimate the start uses) exceed the limit this build installs in the unit (LimitNOFILE, from the build's one table); a check may now give CW-1015, as a warning only (13.1), and a check's codes may have four digits. **Migration:** no tree, key, default, code of validation or `config_hash` changes; a tree that needs more than 65,536 descriptors now has a warning at stage 7. A reader of `unit-limits.json` for the general CW-1015 (threads, memory, descriptors) is `scada-conf`'s, later: it takes a file without `nofile` as no limit and fuzzes its parser. |
| 0.66 | 2027-01-01 | Ruled by the committee under the product owner's delegation (#136 batch 2, C-10 option A, https://github.com/Malekkz/MBox/issues/136#issuecomment-8073319365; #591, D-385; driver interface contract 0.77). 10.6: **CW-642**, a write list that holds its unit longer than its shortest poll period, `idle_timeout` or `keepalive`, from the shared driver framework at stage 7. Migration: a tree with such a list gets one more warning; nothing is refused. |
| 0.67 | 2027-01-01 | Ruled by the committee under the product owner's delegation (#613, https://github.com/Malekkz/MBox/issues/613#issuecomment-8130851390; D-402), with tag database contract 2.12. 12.5: two generated tags per process, owned by `tagd`: `sys.proc.tagd.retain.<process>.failing` (BOOL) and `sys.proc.tagd.retain.<process>.write_failures` (UINT64), for every process of 12.2 and every driver process, whether the retained values of the process's owners reach the disk. **Migration:** no file changes: the tags are generated. Every tag set gains two tags per process, so every `config_hash` changes. As with 0.21 and 0.25 (D-271, D-304), the first start after the upgrade validates the active tree in `scada-conf --observe`, finds the new tags and commits the tree again (origin `generated`); no manual commit is needed, and that commit causes one generation change. So every `config_hash` changes, and each site makes one generation change at the first start after the upgrade; at it, kept outputs follow the generation-change rules (driver interface 10 and 13.5), as at any generation change. A tree at `limits.max_tags` holds that many fewer tags of its own (16 for the seven services and one driver); one within 16 of the limit is refused with CF-1001 after the upgrade. A rollback commits the tree again without the tags. `meta.json` stays format 1. |
| 0.68 | 2027-01-01 | Ruled by the committee on #696 (D-418; C++ and Linux systems, under the owner's delegation). **Review by a person: the check child's containment.** 13.1: `RLIMIT_CPU` of the check child and the validation child is split: soft at the limit (10 s; D-205's value), hard one second more. The kernel ends a check at the soft limit with `SIGXCPU`, which CF-1012 names "it exceeded its CPU limit of N s" by the signal alone; before, soft equal to hard ended it with `SIGKILL`, and a CPU-limit end on a loaded unit could read "it ended by signal 9", because `wait4`'s CPU time can be a third short of the tick-sampled time the kernel counts. A check that catches, ignores or blocks `SIGXCPU` is ended by `SIGKILL` at the hard limit, "it ended by signal 9"; the containment bound is N + 1 s of CPU. Both children make themselves non-dumpable first in their mode, so that no `core_pattern` helper starts; test 22 allows that one `prctl`, and runs as root with the traced check as the check user. **Migration:** no tree, key, default, code, file format or `config_hash` changes. A check the CPU limit ends is reported "it exceeded its CPU limit of N s" on a loaded unit too. A check that ignored `SIGXCPU` gets one second more of CPU than before, inside its wall-clock limit. |
| 0.69 | 2027-01-01 | Ruled by the committee under the product owner's delegation (#613, https://github.com/Malekkz/MBox/issues/613#issuecomment-8130851390; D-401), and by SCADA on the plan's Q1 and Q2. 7.2: three keys of `on_control_loss` for the fail-safe latch, `latch_after` (0 to 100; 3 for a `safe` or `release` action, 0 for `hold`), `latch_window` (1m to 24h, 10m) and `latch_clear_after` (0s to 24h, 30m; 0s never), with what the latch does; carried out for local outputs from D-401, for protocol drivers with phase 5's fail-safe (driver interface contract 8.13). 10.7: **CF-726**, `latch_after` above 0 with a `hold` action. 12.5: `<output>.failsafe` keeps its state in bits 0 and 1 and shows LATCHED in bit 2 (4 to 7), and is `retain` and `retain_now` for an output whose control-loss action is `safe` or `release`. 13.3: each fail-safe entry carries the three keys, required in format 1. 4.10: the key list. **Migration:** the latch is on by default for every output whose control-loss action is `safe` or `release`, from the driver interface contract version that carries it out (D-401); in this version the keys are validated, resolved and compiled, and nothing acts on them. A consumer of `<output>.failsafe` must mask it: a reader testing `== 3` for FAILED would miss 7. The tag becomes retained for those outputs, so `config_hash` changes for every tree with one: one generation change at the first start after the upgrade. The expanded format stays 1, and its fail-safe entries now have 10 fields, each required, with no default at load: a stored version from before 0.69 is refused by a driver of this build until the tree is committed again. **Commit right after the upgrade** (`scadactl config commit`); until then no channel is served and outputs stay at their `on_shutdown`. At a start, no channel runs (`config_state` 2); at a reload, the running version stays. The refusal's ERROR (`driver-config-refused`) names the missing key and this remedy (as for 0.27 and D-317). A tree with `latch_after` above 0 on a `hold` output is refused (CF-726); no tree this software accepted before writes the key. |
## Annex A. The Modbus protocol schema

The protocol keys of `drivers/modbus/*.yaml` and of templates with
`protocol: modbus`. Section 4.1 says how they combine with the framework
keys. `scada-conf` runs the protocol's `configure` on them (section 13.1).

### A.1 Channel and device keys

| Key | Object | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `type` | channel | `rtu`, `tcp`, `rtu_over_tcp` | required | `rtu_over_tcp`: RTU frames with their CRC over a TCP connection (serial servers, some meters' ports). `ascii` and `udp` are reserved |
| `device` | channel, `rtu` | absolute path under `/dev/`, no `..`, at most 255 bytes | required | The serial port. Prefer the stable names (`/dev/serial/by-id/...`, `/dev/serial/by-path/...`): a USB adapter's `ttyUSBn` changes when it is plugged in again. A link must stay within `/dev`. Two channels on one path are CF-620; the driver opens the port exclusively |
| `baud` | channel, `rtu` | One of the standard terminal rates of Linux: 300, 600, 1,200, 1,800, 2,400, 4,800, 9,600, 19,200, 38,400, 57,600, 115,200, 230,400, 460,800, 500,000, 576,000, 921,600, 1,000,000, 1,152,000, 1,500,000, 2,000,000, 2,500,000, 3,000,000, 3,500,000, 4,000,000. Another is CF-205; one outside 300 to 4,000,000 is CF-204 (#136 c17.1, D-381) | 19,200 | Non-standard rates (`termios2`, BOTHER) are not supported. A listed rate the port refuses is a connect error with its own diagnostic, never the nearest rate |
| `data_bits` | channel, `rtu` | 8 | 8 | RTU frames have 8 data bits; 7 belongs to ASCII, which is reserved (CF-622) |
| `parity` | channel, `rtu` | `none`, `even`, `odd` | `even` | |
| `stop_bits` | channel, `rtu` | 1, 2 | 1 | |
| `turnaround` | channel, `rtu` | duration, `0ms` to `1s` | `0ms` | Least silence before the next request, on top of the 3.5 characters of the protocol, measured from the last byte received |
| `rs485` | channel, `rtu` | reserved | | Direction control by the kernel (`direction`, `rts_active`, delays, `receive_own`). Phase 2 relies on adapters and transceivers that switch direction themselves; the driver never toggles modem lines |
| `host` | channel, `tcp`, `rtu_over_tcp` | IPv4 or IPv6 address, written literally | required | Host names are reserved (ruling O-7): resolving a name has no deadline the driver can enforce. Loopback, multicast and broadcast addresses are CF-622 |
| `port` | channel, `tcp`, `rtu_over_tcp` | 1 to 65,535 | 502 | Devices use other ports too. Two channels to one host and port are CW-621 |
| `connect_timeout` | channel, `tcp`, `rtu_over_tcp` | duration, `100ms` to `60s` | `3s` | |
| `local_address`, `tls` | channel, `tcp`, `rtu_over_tcp` | reserved | | A fixed source address (for devices with client allow-lists); TLS with secret references |
| `connections` | channel | reserved | | Main and backup connections for one device (X-3) |
| `unit_id` | device | 0 to 255 on `tcp`; 1 to 247 on `rtu` and `rtu_over_tcp` | required | Unit 0 on TCP is an ordinary unit (some devices answer only on it); a Modbus TCP gateway may answer for itself on 255. On `rtu_over_tcp` the frames reach a serial bus behind the gateway, where 0 is a broadcast and 248 to 255 are reserved; a gateway that answers for itself takes a unit id of that bus (0.24). RTU broadcast (unit 0) is not used |
| `functions` | template, device | list from 1, 2, 3, 4, 5, 6, 15, 16 | all eight | Functions the device supports. The driver uses no other (CF-615), and substitutes where it can: 16 for 6, repeated 5 for 15, 3 for 4 only where `read.input_as_holding` says the tables are the same. Function 23 is reserved. Ruled by the product owner (X-17); this reads reference 6.4 as the minimum set |
| `address_base` | template, device | 0, 1 | 0 | `register` values are as the device documents them: with base 1, register 1 is protocol address 0. No other arithmetic is applied: a documented "40001" is written as the register the document means with its base, never as an offset of 40,000 |
| `read` | template, device | read rules (A.4) | as A.4 | |

### A.2 Addresses

```yaml
address: { table: holding, register: 200, type: float32, word_order: little }
address: { table: holding, register: 210, type: uint16, field: [4, 7] }
address: { table: coil, register: 12 }
address: { table: holding, parts: [ { register: 31 }, { register: 30 } ], type: uint32 }
address: { table: holding, register: 300, type: string, length: 16, encoding: ascii }
address: { table: input, register: 40, type: epoch, width: 32, resolution: 1s }
```

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `table` | `coil`, `discrete`, `input`, `holding` | required | The four Modbus tables. The read function follows from it: 1, 2, 4, 3 |
| `register` | integer or expression | required unless `parts`, or a write-only point with `write.on` and `write.off` | The address in the table, with `address_base`; 0 to 65,535 after the base (CF-603) |
| `type` | below | `bool` for coils and discrete inputs, `uint16` otherwise | Raw type |
| `byte_order`, `word_order` | `big`, `little` | `big`, `big` | Byte order within a register, register order within a multi-register value; template default, overridable per instance (`defaults`) and per point |
| `bit` | 0 to 15 | none | One bit of a register: a BOOL, numbered by the template's `bit_order` |
| `field` | `[lo, hi]` | none | A bit field of a register or of a multi-register value, extracted and shifted down. Only an integer raw type (`int8`, `uint8`, `int16`, `uint16`, `int32`, `uint32`, `int64`, `uint64`) takes one, and `hi` is less than its width in bits (8, 16, 32 or 64); another is CF-603 (D-394). With a signed raw type (`int8`, `int16`, `int32`, `int64`), the field is sign-extended from bit `hi` |
| `byte` | `high`, `low` | none | For `int8`, `uint8`: which byte of the register |
| `parts` | list of `{ register }`, most significant first | none | A value from registers that are not adjacent, in this order |
| `length` | 1 to 256 bytes | required for `string`, `bytes` | |
| `encoding` | `ascii`, `utf8`, `latin1` | `ascii` | For `string` |
| `padding` | `nul`, `space` | `nul` | For `string`: the byte stripped from the end of the text; without the key, NUL bytes are stripped. A `bytes` value is never stripped |
| `count` | 2 to 4 | required for `mod10k` | Registers of a modulo-10,000 value: each register holds 0 to 9,999 (unsigned); `word_order: little` (the usual form) puts the least significant first; a register above 9,999 makes the value BAD with OUT_OF_RANGE |
| `width`, `resolution` | 32 or 64; `1s`, `1ms`, or `<n>ns` | required for `epoch` | Integer time since 1970-01-01 (other bases are reserved) in steps of `resolution`; converted to INT64 ns UTC, with `device_time` |
| `fields` | list of `year`, `year2`, `month`, `day`, `hour`, `minute`, `second`, `ms` | required for `datetime` | One field per register, from `register` on, in this order; `year2` is a two-digit year of 2000 to 2099. Converted with `device_time`. Packed and BCD forms are reserved |
| `device_time` | as for a device (4.6) | the device's | For one value whose time base differs from the device's |
| `unit_id` | as the device's | the device's | The unit id of this point, for one device that answers on several unit ids (ruling X-4) |
| `write` | write encoding (A.5) | plain write of the value | For points with `access: rw` or `wo` |

Raw types: `bool`, `int8`, `uint8`, `int16`, `uint16`, `int32`, `uint32`,
`int64`, `uint64`, `float32`, `float64`, `string`, `bytes` (as `string`
without decoding, shown as hex), `mod10k`, `epoch`, `datetime`. A 24-bit value
in a 32-bit pair is `uint32` (or `int32`) with `field: [0, 23]`. A value of
more than one register may start at any register, odd or even. A string tag
holds at most 250 bytes (tag database contract 14): a longer device string is
cut to 250 bytes and written with OVERFLOW.

Double points (`kind: double_point`, section 5.3) take one of these address
shapes:

| Shape | Example | `states` |
| --- | --- | --- |
| Two bits | `{ on: { table: holding, register: 60, bit: 4 }, off: { table: holding, register: 60, bit: 5 } }` | Integer keys: the raw code is on bit × 2 + off bit (section 1.2). Default `{ 0: 0, 1: 1, 2: 2, 3: 3 }`: off set alone is 1 (open), on set alone is 2 (closed) |
| Three bits | `{ on: {...}, off: {...}, fault: {...} }` | As two bits; a set fault bit gives 3 |
| Two coils or discrete inputs | `{ on: { table: discrete, register: 20 }, off: { table: discrete, register: 21 } }` | As two bits |
| A 2-bit field | `{ table: holding, register: 61, field: [0, 1] }` | Required: raw 0 to 3 to the four codes |
| An integer | `{ table: holding, register: 62, type: uint16 }` | Required |

### A.3 Device addresses on a channel

Reference 12.5 says "no overlapping or duplicate device addresses on a
channel". For Modbus this contract reads a device's address as the set of
`(unit id, table, register)` its points read or write. Ruled by the product owner (X-4).

- Two devices on one channel may share a unit id when their sets are
  disjoint: slices of one gateway unit, each a device of its own. Overlap
  is CF-601. Each is demoted on its own failures; the driver counts failures
  per (channel, unit id) for devices that share one, so that a dead gateway
  unit does not cost each slice its own time-outs (driver interface
  contract).
- One device may answer on several unit ids: its default `unit_id` and the
  `unit_id` of some point addresses.
- Within one device, two points may not use the same register of one table
  for different values (CF-602), except that bits and bit fields of one
  register, and a register and its bit points, may share it, and that
  several write-only (`wo`) points may share a command register when the
  bits each can write are disjoint (A.5): they write, they do not read, so
  they do not overlap.
- The same data in two tables (a register readable as bits and as a register)
  is a template choice; the driver never merges across tables.

### A.4 Read rules

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `max_registers` | 1 to 125 | 125 | Registers per read |
| `max_bits` | 1 to 2,000 | 2,000 | Bits per read |
| `max_gap` | 0 to 124 | 0 | Unrequested registers a block read may bridge |
| `gap_policy` | `illegal`, `reads_zero`, `reads_sentinel` | `illegal` | What the device does with an unmapped register: an exception, zeros, or a marker. With `illegal`, `max_gap` must be 0 (CF-208); bridged registers are never decoded |
| `max_write_registers` | 1 to 123 | 123 | Registers per write |
| `input_as_holding` | bool | `false` | The input table is the holding table (for function substitution) |
| `ranges` | list of ranges | none | Below |

A **range** is `{ kind, table, first, last, unit_id }` (registers, with
`address_base`; `unit_id` optional, default the device's):

| `kind` | Meaning |
| --- | --- |
| `side_effect` | Reading these registers changes the device (latch bits that clear, a pointer that moves). Every point decoded from the range is served by one read of it per poll, so all must share a poll group (CF-610). The range is never retried after a lost answer, never read by `READ_NOW`, a keep-alive, an identity check or a demotion probe, and never split. A status word that clears on read and also qualifies values (`quality_from`) is one such range; the points that use it read it in the same read |
| `exclusive` | Read alone, in a request of its own, never merged with anything else (a record pointer). Implies everything of `side_effect` |
| `atomic` | Always read in one request and never split; a multi-register value is always atomic |
| `no_read` | Never read, also not inside a block (an event log the driver must not disturb). A readable point or an identity check that reads any of it is CF-610 (stage 5); writing it is allowed |

Ranges of different kinds must not overlap (CF-610). The block plan the
driver makes from these rules is its own (driver interface contract), and
shown in its diagnostics.

### A.5 Write encodings

`write` on a point with `access: rw` or `wo`. The value written is the raw
value of section 7.2, unless a key below says otherwise.

| Key | Type | Meaning | Example |
| --- | --- | --- | --- |
| `function` | `5`, `6`, `15`, `16`, `auto` | The function. `auto` (default): 5 for one coil, 6 for one register (16 if the device lacks 6), 16 for more | `{ function: 16 }` for a device that accepts only 16 |
| `value` | raw pattern | A fixed value written whatever is commanded, for "write anything to act" registers. With `trigger`, `pulse` | `{ value: 1 }` on a reset register |
| `values` | map from commanded value to raw pattern | The raw value per commanded value: inverted polarity, codes | `{ values: { true: 0, false: 1 } }`; for `double`: `{ values: { 1: 0x0002, 2: 0x0001 } }` |
| `on`, `off` | `{ table, register, value }` each | Separate registers or coils for the two directions (`double`, `single`, `step`); the commanded value selects one, and its `value` is written | `{ on: { table: holding, register: 501, value: 0xFF00 }, off: { table: holding, register: 502, value: 0xFF00 } }` |
| `mask` | raw pattern | For a whole-word command register: the bits this point sets; the other bits are written 0. Never a read-modify-write, never a stale image sent again. Several outputs may share one command register if the bits each can write are disjoint: a `mask` point writes its mask, a `values` point the patterns of its map, and the union of one point's patterns must not meet another's (CF-602) | `{ function: 6, mask: 0x0010 }` writes 0x0010 for `true`; `false` is refused (an `on_only` output) |
| `type` | raw type | The raw type written, when it differs from the type read | `{ type: int16 }` |
| `quantity` | 1 to 123 | Registers the device expects in the request, when it is more than the value's own; the rest are written 0 | `{ quantity: 2 }` |

- `value`, `values`, `on` and `off`, and `mask` exclude each other (an
  exclusive group, section 4.5).
- An encoding states the pattern written for each commanded value, so it
  excludes the point's `invert` (4.7): an output whose target has both is
  CF-646, given by the driver framework's compile at stage 7 (driver
  interface contract 17.1; 0.31).
- A coil target of a `single` output is BOOL. The target of a `double`
  output is INT64 with the codes 1 and 2 (section 7.2), also when its
  address is two coils with `on` and `off`; its `value_type` is derived as
  `int64` from the kind, so no override is written.
- A whole-word write of one point writes 0 to the bits of the other points
  that share the register. Whether writing 0 to a bit cancels what that
  bit holds is a property of the device, and the template author must know
  it.
- Example of a shared command register: a breaker as `values: { 1: 0x0001,
  2: 0x0002 }` and a reset as `mask: 0x0010` on the same register are
  allowed; a second point with `mask: 0x0002` is CF-602.
- Device-side select (roles select, operate, cancel on separate coils) and
  commands with a password register are reserved: they need the ruling on
  X-1 and on sessions with secrets (O-9).

### A.6 Codes of the Modbus `configure`

| Code | Rule | Message |
| --- | --- | --- |
| CF-650 | A read that cannot be planned within `max_registers`, `max_bits`, `max_gap` and the ranges (an `atomic` range larger than `max_registers`, or a `parts` value whose registers one request cannot read), at `configure`; and at the plan (0.61; driver interface contract 2.2, 6.6; #136 D-6, D-384) the points of a `side_effect` or `exclusive` range that one request cannot read, or a value whose companions read two `side_effect` ranges in separate requests | `device {name}: range {range} cannot be read in one request`, which may name the point; at the plan `device {name} cannot be planned: points that must be read together exceed one request` or `... a value and its companions read two side-effect ranges in separate requests` |
| CF-651 | A function that the address needs and `functions` excludes, with no substitution | `point {name} needs function {fn}` |
| CF-652 | A write encoding that does not fit the target's table (a `mask` on a coil, a `value` wider than the register) | `point {name}: {reason}` |
| CF-653 | A `side_effect` or `exclusive` range read by an identity check or a keep-alive request | `device {name}: range {range} cannot be read by {use}` |

## Annex B. The `io` protocol schema

Decision D-101. The protocol keys of `drivers/io/*.yaml` for `scada-io` (reference 6.5, #107).
The hardware abstraction layer resolves every name; no path is written in
the tree, so that no distribution-specific path appears in configuration
(`CLAUDE.md`).

A template of `protocol: io` takes no `read`: `scada-io` reads its lines
and channels each scan, with no read rules to give. Its `read` is CF-201
at stage 3 (#136 c24.11, D-388).

### B.1 Channel keys

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `backend` | `simulator`, `gpio`, `iio` | required | Reference 6.5. Vendor backends are added as further values |
| `chip` | text | required for `gpio` | The GPIO chip by its label, as the kernel reports it, never by `gpiochipN` (the number can change between boots), nor by a `/dev/` path (CF-666, 0.26.1); at most 31 bytes, the kernel's field less its NUL (CF-669, 0.45) |
| `device` | text | required for `iio` | The IIO device by its name, never by `iio:deviceN` |
| `scan` | `auto`, `every_cycle`, `helper` | `auto` | `every_cycle`: read and written by the scan thread in every cycle; only for lines whose calls do not sleep (a memory-mapped controller). `helper`: read and written by a helper thread that hands samples to the scan and takes its writes, safe-state writes included, one helper cycle later (driver interface contract); for GPIO expanders on I2C or SPI, whose calls sleep or take milliseconds. `auto`: `scada-io` chooses at run time from the bus the chip sits on: `every_cycle` only when the chip and every ancestor device are on the platform bus (memory-mapped); `helper` when any ancestor is on another bus (I2C, SPI, USB, a multi-function device on such a bus). An IIO channel is always read through the helper in phase 2. An output is served on the scan thread only (0.64; D-411): not with `helper` (CF-671), and with `auto` only where the chip is on the platform bus, which `scada-io` finds at its open; elsewhere the channel is refused there and logged `io-outputs-not-served` (driver interface contract 13.1). With an explicit `every_cycle` each output of a `gpio` channel is CW-673 |

The kernel does not report whether a chip's calls sleep, so validation cannot
know it and does not depend on the hardware present: an explicit `scan:
every_cycle` is CW-660. At run time a channel whose calls on the scan thread
are repeatedly slow is moved to the helper, with a diagnostic, by the rule of
the driver interface contract (13.1): three calls above 1 ms within 1,000
cycles, and only while the scan thread runs under `SCHED_FIFO`; otherwise
the slow calls are counted and alarmed and the channel is never moved. The
move lasts until `scada-io` restarts; it is not stored.

Validation does not look for the lines, chips and IIO channels named: the
check mode opens nothing (13.1). A name that is not present on the unit is
found when `scada-io` requests the line: that channel fails (its points
COMM_FAIL, a diagnostic tag and a log record), the tree is not refused, and
the other channels run.

**An output that no process drives.** While a channel is not open (its
device absent, its open failed, `scada-io` stopped or starting), no
process holds its lines, and each output line sits at the level its
binding leaves it at (0.26, #107):

| Binding | Level of an undriven output line |
| --- | --- |
| `gpio` | Whatever the controller and the board give a released line, and, before any request since power-on, the line's reset or firmware state. The kernel releases a line when the descriptor that holds it closes, a process's death included, and promises no level afterwards: most controllers keep the last level, some let the line float, and a pull resistor on the board decides a floating line. An output whose safe level must hold while no process runs needs a controller that keeps its last level or a hardware pull to its safe level (B.4) |
| `iio` | None: phase 2 reads IIO channels only, so an `iio` channel has no output |
| `simulator` | The level last written, or the level the test set with the simulator's control tool; never one the backend chooses (B.3) |

`simulator` is for tests and commissioning without hardware: a tree with
a channel of `backend: simulator` is valid, and each such channel gives
CW-664, so that a tree meant for a unit does not run simulated I/O
unnoticed: its inputs are not read from hardware, and its outputs are not
written to hardware, so a command to one reaches nothing. `scada-io` also logs a WARNING for it at every start (driver
interface contract 11.3).

### B.2 Points

| Key | Type | Default | Meaning |
| --- | --- | --- | --- |
| `line` | text or 0 to 1,023 | required for `gpio` | The line by its name, or its offset on the chip; a name of at most 31 bytes, the kernel's field less its NUL (CF-669, 0.45) |
| `direction` | `input`, `output` | required for `gpio` | |
| `active_low` | bool | `false` | |
| `bias` | `none`, `pull_up`, `pull_down` | `none` | |
| `debounce` | duration, `0ms` to `1s` | `0ms` | Digital inputs (reference 6.5) |
| `at_start` | `hold`, `safe` | required for an output | A line requested as an output must be given a level when it is requested. `hold`: the line is first requested as it is (no direction given, so a driven output keeps being driven), its level read, and then kept as an output at that level; a line found as an input (the first start after a boot) becomes an output at the level read. `safe`: it is requested at the output's `safe_state`. Reference 14.4's "not driven until one full control cycle" means `hold` here |
| `channel` | text | required for `iio` | The IIO channel by its name (`in_voltage0`) |
| `filter` | duration, `0ms` to `60s` | `0ms` | First-order filter time constant of an analog input (reference 6.5), applied after the scale and the clamp by backward Euler, `y = y' + (x − y') · dt / (τ + dt)` (DI 5.1 step 4; 0.60, D-412). The first valid sample is its value; a BAD sample, or a held value that turns BAD past `max_age`, starts it again from the next valid one; a held value otherwise leaves it; it starts again at a reopen and with each generation. Its effective time constant differs slightly from τ where `dt` is comparable to τ. `0ms`: no filter |
| `clamp` | `[min, max]` | none | Clamping of an analog value after scaling and before the filter (reference 6.5; DI 5.1 step 4; 0.60, D-412): a value outside is the bound, and a sample clamped is UNCERTAIN with OUT_OF_RANGE, while it is clamped. A value the raw range refuses is BAD (`raw_range`, 4.7). A clamped sample reads UNCERTAIN, so an interlock or a fail-safe condition that requires its input GOOD treats the point as not GOOD while it is clamped: a command it guards may be refused at the bounds |

**No `invert` on a line** (0.59, #664). A point of an `io` channel does
not take `invert: true` (4.7), input or output, nor does one of its `bits`
(5.4): CF-672, at the key. A line's inversion
is `active_low`, which the kernel applies to reads, to writes, to the level
an output is requested at (`at_start`) and to the stop step's writes (B.4),
so that the stored safe state is the level on the wire. `invert` beside
`active_low` would be a second inversion, and the two would cancel each
other unseen. `invert: false`, the default, changes nothing and is
accepted.

**Drive** (0.64). An output line is driven push-pull: high and low are both
driven. There is no key for an open-drain or open-source line. `bias` is the
line's own key above.

**One line, one point.** No two points use one line (CF-662), so an input
cannot read back an output's own line. An output whose state must be
read back (`feedback`, 7.2) names a separate feedback line, wired on the
board to what the output drives, as an input point of its own.

**Every output line belongs to an output.** A point that its binding
requests as an output (`direction: output`) must be the target of an
output (7.2); otherwise it is refused, CF-663 (0.26, #107). Such a line
would have an `at_start` but no `safe_state`, no `on_shutdown` and no
`on_control_loss`: nothing would say what the stop step (B.4) or the
fail-safe state machine does with it.


A writable point of an `io` channel has no `write_limits`, and no
`storage: nvm`, which would give it the default limits of 7.2 (CF-623;
D-275). An input is never written, so its keys are not refused. A local
line has no flash to wear, and a limit would leave the output, after a
crash, at the level it had before: the stop step (B.4) could not write it
without the budget the process kept, while every other output goes to its
safe level. `storage` stays required for a writable `io` point (CF-619),
and `volatile` is the only value it accepts (CF-623).
Scaling uses the common `scale` of section 4.7. Phase 2 reads single IIO
values only, through the helper; buffered capture and IIO analog outputs
need set-up that the service user cannot do, and are reserved in both
contracts.

### B.3 Simulator

`backend: simulator` has the same point keys and a `profile` per point
(`constant`, `ramp`, `sine`, `square`, `random`, with their parameters), so
that every other component can be tested without hardware (reference 6.5).
A simulator point with `line` is a digital line, `direction` required as
for `gpio`; one with `channel` is an analog input, as for `iio`. A digital
line's `active_low` inverts its level as the kernel does on a `gpio` line
(0.59, #664): an input reads the inverse of its profile's or the tool's
level; an output's writes, its `at_start` level and the stop step's writes
put the inverse of the ordered level on the line, and that is the level
the shared state reports.

A `profile` gives an input's raw value as a function of the time `t`
since its channel's latest open (CLOCK_MONOTONIC; `t` starts again at 0
when the channel opens again), before `scale`, `filter` and `clamp`. An
analog input's raw value is a real number (IEEE 754 binary64), not
rounded to an integer as IIO's `_raw` is; a digital line's is 0 or 1. Its
keys, besides `type`, which is required (0.26, #107):

| `type` | Keys (default) | Raw value at `t` |
| --- | --- | --- |
| `constant` | `value` (0) | `value` |
| `ramp` | `min` (0), `max` (required), `period` (required) | `r(f)` with `f = (t mod period) / period`: rises linearly from `min` to `max` over `period`, then starts again at `min` |
| `sine` | `min` (0), `max` (required), `period` (required), `phase` (`0ms`) | `r(0.5 * (1 + sin(2π (t mod period + phase) / period)))` |
| `square` | `min` (0), `max` (1), `period` (required), `duty` (0.5) | `max` for the first `duty * period` of each period, then `min` |
| `random` | `min` (0), `max` (required), `period` (required), `seed` (0) | in period `k = floor(t / period)`: `r(u(k))`, with `u(k)` below |

- `r(x)` maps `x` in `[0, 1]` onto `[min, max]` in binary64, each
  operation rounded on its own (no fused multiply-add) (0.26.1): when
  `min <= 0 <= max`, `x * max + (1 - x) * min`, whose two terms have
  opposite signs and cannot overflow; otherwise `min + x * (max - min)`,
  where `max - min` cannot overflow either. (0.26 wrote
  `min + (max - min) * x` for every case, which is not finite for ends
  such as -1.7e308 and 1.7e308.) `ramp` and `random` give the same bits
  on every platform. `sine` does not: `sin` is the C library's, whose
  last bit can differ between platforms.
- `u(k)` is SplitMix64, named so that a run gives the same values on
  every run and platform: with all arithmetic on unsigned 64-bit integers
  modulo 2^64, `z = seed + (k + 1) * 0x9E3779B97F4A7C15`; then
  `z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9`;
  `z = (z ^ (z >> 27)) * 0x94D049BB133111EB`; `z = z ^ (z >> 31)`; and
  `u(k) = (z >> 11) * 2^-53` in binary64, in `[0, 1)`. No library
  distribution is used, since those differ between implementations.
- `period` and `phase` are durations, `period` `10ms` to `1h`, `phase`
  `0ms` to `period`. `min`, `max` and `value` are numbers with `min` below
  `max`; `duty` is a number above 0 and below 1; `seed` an integer of 0 to
  2^32 - 1.
- A digital line (`line`) takes only `constant` (`value` 0 or 1) and
  `square` (`min` 0 and `max` 1, their defaults); `ramp`, `sine` and
  `random` need an analog input (`channel`).
- A point without `profile` is `constant` 0. An output takes no `profile`:
  its level is what `scada-io` writes, which the simulator reports.
- A value the test sets with the simulator's control tool (driver
  interface contract 14) replaces the profile's until the test clears it.
- CF-665 refuses each of these, naming the point, the type and what is
  wrong:
  - a `profile` without `type`, or with a `type` not in the table;
  - a key the type does not take, or a value of the wrong type or out of
    its range;
  - a required key missing (`max` and `period` where the table says so);
  - `min` not below `max`;
  - a `min`, `max`, `value` or `duty` that is not finite (YAML `.inf`,
    `-.inf`, `.nan`);
  - on a digital line: `ramp`, `sine` or `random`; a `constant` whose
    `value` is not 0 or 1; a `square` whose `min` and `max` are not 0 and
    1;
  - a `profile` on an output.

### B.4 Outputs at a crash

- The kernel releases a GPIO line when the descriptor that holds it closes
  and promises no level afterwards: most controllers keep the last level,
  some do not. A crash of `scada-io` therefore leaves its local outputs as
  the hardware leaves them; the process that died cannot drive a safe state.
- After every stop of `scada-io`, a crash included, the service manager runs
  a small stop step (#107 builds it, from the expanded file of section
  13.3). It acts on the same outputs in both contracts: an output whose
  `on_shutdown` is `safe` is requested at its `safe_state`, one whose
  `on_shutdown` is `release` at `limits.release`, and an output with `hold`
  is not touched. Then it releases the lines and exits.
- **After the stop step nothing is promised.** The kernel promises no level
  for a released line. A safe level that must stay while no process runs
  is a deployment requirement: the output is on a controller that keeps
  its last level after release, or has a hardware pull to its safe level.
- The stop step reads the expanded file whose `config_hash` is that of the
  `current` generation, which survives a crash of `scada-io` in shared
  memory (13.5, "the expanded file of a generation"), and the active
  version's only when there is no generation. So it drives the outputs
  `scada-io` was running, not an output a newer, not yet applied version
  adds; an output removed by an applied commit is not driven.
- The service manager runs the step after every stop, also an orderly stop
  (the outputs are then already in their state; writing it again is
  harmless) and a failed start. It exits 0 when `scada-io` has no channel,
  and has a time bound of its own of 5 s (a bus call can take the adapter's
  time-out). It does not run on a power cut, a kernel fault or a watchdog
  reset: that is the hardware default's case (reference 14.4).
- A hung system is covered by the hardware watchdog and the outputs'
  hardware default (reference 14.4).

### B.5 Codes of the `io` `configure`

| Code | Rule | Message |
| --- | --- | --- |
| CW-660 | `scan: every_cycle` given explicitly (B.1) | `channel {name}: every_cycle is only for a controller whose calls do not sleep` |
| CF-662 | Two points on one line | `points {a} and {b} use line {line}` |
| CF-663 | A point requested as an output that no output targets (B.2; 0.26) | `point {name}: line {line} is an output line that no output targets` |
| CW-664 | A channel with `backend: simulator` (B.1; 0.26) | `channel {name}: simulated: inputs are not read from and outputs are not written to hardware` |
| CF-665 | A `profile` that B.3 does not allow (0.26) | `point {name}: profile {type}: {what}` |
| CF-666 | `chip` names a GPIO chip by number (`gpiochipN`) or by a path (`/dev/…`), either of which can change between boots; name it by its label (B.1; 0.26.1) | `channel {name}: chip {chip}: name the chip by its label, not by number or path` |
| CF-667 | More than 18,000 points in an `io` file with an output: `scada-io` could not read the new version within the 500 ms it has at a coordinated restart (driver interface contract 13.5), and every output would take its `on_shutdown`. The limit is provisional until the target board is measured (0.41) | `{n} points in a configuration with outputs, the limit is {limit}` |
| CW-668 | 3,500 points or more in an `io` file with an output: on a loaded unit the read may take longer than that. Provisional as CF-667's limit (0.41) | `{n} points: on a loaded unit a coordinated restart may not read them in time, and every output then takes its on_shutdown` |
| CF-669 | A `gpio` chip label (B.1) or line name (B.2) of 32 bytes or more: the kernel's field holds 31 and the NUL, so the name can never match, and the channel's open fails (D-345). Counted in bytes (0.45) | `channel {name}: {chip\|line} {value} is longer than 31 bytes` |
| CF-670 | Withdrawn (0.60, D-412): an analog input's `filter` other than `0ms`, or its `clamp` (B.2), was refused while neither was applied (0.58, D-405). The number is not used again | none |
| CF-671 | An output (section 7) whose target is a line of a channel with `scan: helper` (`gpio` or `simulator`), of an `iio` channel, or of a `gpio` channel where the build has no `gpio` backend (driver interface contract 13.1; D-355, D-411): this build does not serve it, so the line would have no writer and no stop step. Given by the check mode (stage 7) only, at the output's target line; `scada-io`'s own compile goes by the same rule and runs such a channel of a tree that was active before as not run (driver interface contract 11.3; D-305) (0.57, 0.64). One case the check cannot know: `scan: auto` on a chip off the platform bus, refused at the open (B.1) | `channel {name}: output {output}: {reason}`, the reason `outputs on a helper channel are not served by this build (D-355)`, `an iio channel serves no outputs yet` or `the gpio backend is not in this build` with its cause |
| CF-672 | `invert: true` on a point of an `io` channel, input or output, or on one of its `bits` (4.7, 5.4, B.2): a line's inversion is `active_low` (0.59, #664) | `{point}: invert is not used on scada-io lines; use active_low` |
| CW-673 | An output whose target is a line of a `gpio` channel with an explicit `scan: every_cycle` (B.1; 0.64, D-411), at the target line. The file does not say where the chip sits, so the text is conditional; `scada-io` warns at run time, `io-outputs-bus-may-stall`, when the chip is off the platform bus (driver interface contract 11.3) | `channel {name}: output {output}: on an I2C, SPI or USB chip a hung bus stalls the scan: scada-io exits and every local output goes to its on_shutdown; use scan: auto unless the chip is memory-mapped` |

CF-660 and CF-661 were removed in 0.3 and CW-661 in 0.4; none is used
again. 663 to 672 are new numbers. Every code of this table is given by the `io` `configure` at
stage 7, through the check mode (13.1), as CF-662 and CW-660 are
(D-123).

## Annex C. Keys with several shapes

Every key that takes more than one shape, with its shapes, so that the JSON
Schema files of #100 list them (`oneOf`) and a reader finds them in one
place.

| Key | Shapes |
| --- | --- |
| `logging` | a policy name; `none`; `{ policy, <settings> }`; `{ <settings> }` complete (section 6) |
| `feedback` | a tag reference; `{ on, off }` of two BOOL tags; `{ tag, within, settle }` (7.2) |
| `safe_state` | `off`; `on`; `hold`; `{ value }`; `{ raw }` (7.2) |
| `limits.release` | `{ value }`; `{ raw }` (7.2) |
| `interlocks` | a list of interlock references; `{ on: [...], off: [...] }` (7.2) |
| A bit definition (`bits`) | a name; `{ name, invert, description, alarms, logging, retain }` (5.4) |
| `invalid_values` | in a point: a list of patterns or `{ raw, action, flags, reason }`; in `defaults`: a map from raw type to such a list (4.7) |
| `on_invalid`, `action` | `bad`; `keep_last`; `{ substitute: <value> }` (4.7) |
| `alarm_on` | a value; a list of values; enumeration names (8) |
| `blocks[].in` sources | a tag reference; `<block>.<pin>`; a literal; `{ tag, max_age }`; `{ from, prev: true }` (9.2) |
| `good_when` (health) | a value; a list; `{ field, equals }` (4.9) |
| `identify` entries | `{ address \| point, equals \| in \| range \| pattern }` (4.8) |
| `counter` | `{ limit, at_limit, on_decrease }` (5.3) |
| `states` | a map from integer raw code to 0 to 3 (5.3; for bit shapes the code is on bit × 2 + off bit, A.2) |
| `restart_indication` entries | `{ point, rule: decreases \| changes \| { equals } }` (4.9) |
| Double-point address | two bits; three bits; two coils; a field; an integer (A.2) |
| `write` (Modbus) | `function`, and one of `value`, `values`, `on` and `off`, `mask`; with `type`, `quantity` (A.5) |
| `enum` | an enumeration reference; an inline map (5.5) |
| `scale` | `{ gain, offset }`; `{ divide_by, offset }` (4.7) |
| `device_time` | `{ zone: utc, trust }`; `{ zone: local, tz, trust }` (4.6) |
| `keepalive` | a duration; `off` (4.6) |

**The JSON Schema files** (D-69) use the 2020-12 dialect, because merging
framework and protocol keys into one object with "a key in neither is
CF-201" needs `unevaluatedProperties`, which `additionalProperties` does not
give across composed schemas. The validator is the project's own, over a
parsed tree that keeps every value's file, line and column, with a fixed
subset of keywords, each mapped to a CF-2xx code. A general validator
library reports neither locations nor these codes and would be a new
dependency. The schemas check files before expansion (expression strings
where numbers are expected); everything after expansion is code.

| Keyword | Meaning | Code |
| --- | --- | --- |
| `type` | The node's kind: `object` a map, `array` a list, `string`, `integer`, `number`, `boolean` a scalar (its type is `x-scada-type`) | CF-203 |
| `properties`, `unevaluatedProperties`, `allOf`, `$ref`, `$defs` | As in 2020-12; `unevaluatedProperties: false` refuses a key that no schema of the object names | CF-201 |
| `required` | Keys that must be given | CF-202 |
| `minimum`, `maximum` | The range of a number or a percentage, compared exactly | CF-204 |
| `minItems`, `maxItems` | The number of entries of a list | CF-204 |
| `enum`, `const` | The allowed values; integers compare by value (`0x10` is 16) | CF-205 |
| `items` | The schema of every entry of a list | as the entry's |
| `oneOf` | A key with several shapes (the table above). A value that fits no shape gives the errors of the shape that takes its kind of node and has the fewest errors | as the shape's |
| `dependentRequired` | A key that needs another | CF-208 |
| `x-scada-type` | The contract type of a scalar, from the table below | CF-203, CF-206, CF-212 |
| `x-scada-min`, `x-scada-max` | The range of a duration or a size, written in its own form (`10ms`, `60s`), or the length in bytes of `text` | CF-204 |
| `x-scada-key-type` | The type of the keys that `unevaluatedProperties` applies to: `integer`, `boolean`, or a name type; keys equal once typed are CF-111 | CF-111, CF-203, CF-212 |
| `x-scada-exclusive` | Lists of keys of which at most one may be given (section 4.5, exclusive groups) | CF-207 |
| `x-scada-reserved` | A reserved key | CF-210 |
| `x-scada-reserved-values` | Reserved values of a key | CF-210 |
| `x-scada-secret` | A key that takes only a secret reference (section 2.6) | CF-213, CF-214 |

Types of `x-scada-type`:

| Type | Text | Grammar |
| --- | --- | --- |
| `string` | Any text, plain or quoted | |
| `text` | Free text: no control characters, at most 1,024 bytes (or `x-scada-max`) | 2.1 |
| `identifier`, `tag_name`, `point_name`, `device_name`, `poll_group_name`, `tier_name`, `protocol_name`, `unit_id` | The names of section 2.1 | 2.1 (CF-212) |
| `process_name` | A process of section 12.2 | 12.2 (CF-212) |
| `integer`, `uint64` | Plain only; int64, or 0 to 2^64 − 1 | 1.2, 2.3 |
| `power_of_two` | An integer that is a power of two | 3 |
| `decimal`, `number` | Plain only; `number` keeps its written form | 1.2 |
| `boolean` | Plain `true` or `false` | 1.2 |
| `duration`, `size`, `percentage` | Plain or quoted | 2.2 (CF-206) |
| `number_or_percentage` | A plain number, or a percentage | 2.2 |
| `expression` | The run-time form of the grammar; its syntax is checked in stage 3 (CF-520, CF-526, CF-528, CF-529), its names and types in stage 5 | 2.4, 5.6 |
| `number_or_expression` | A plain number, otherwise an expression | 1.2 |
| `host`, `host_name`, `ip_address`, `cidr` | A host name (RFC 1123) or an IP address; a host name; an IPv4 or IPv6 address; an address with a prefix length | 3, A.1 |
| `time_zone` | The form of an IANA zone name; whether the zone exists on the unit is not checked | 3 |
| `time_of_day` | `HH:MM`, 00:00 to 23:59 | 3 |
| `https_url` | An `https://` URL | 3 |
| `point_name_template` | A point name that may hold `{<variable>}` of a `repeat` block; checked as a tag name with each variable replaced; the full name is checked after expansion | 2.1, 4.4 (CF-212) |
| `name_pattern` | A pattern of point names (`*`, `?`) that may hold `{<variable>}` | 2.5, 4.4 (CF-212) |
| `raw_pattern`, `raw_pattern_or_nan` | Plain only; 0 to 2^64 − 1, or a negative int64 value; the second also takes `nan` | 2.3, 4.7 |
| `number_or_boolean` | A plain number, or plain `true` or `false` | 4.7, 7.2 |
| `number_or_tag` | A plain number, otherwise a tag name | 4.7 (CF-212) |
| `duration_or_off` | A duration, or `off` | 2.2, 4.6 |
| `ip_literal_host` | An IP address; a host name is reserved in this version (CF-210) | A.1 |
| `dev_path` | An absolute path under `/dev/`, at most 255 bytes, without empty, `.` or `..` components | A.1 |
| `resolution` | `1s`, `1ms` or `<n>ns` with n ≥ 1 | A.2 |
| `config_expression` | The configuration form of the grammar (strings, `IN`, ranges); its syntax is checked in stage 3 (CF-520, CF-526, CF-528, CF-529) | 4.4, 5.6 |
| `for_value` | The `for_value` form of a `repeat` range; its syntax is checked in stage 3 | 4.4, 5.6 |

To any other JSON Schema 2020-12 validator the `x-scada-*` keywords are
annotations, so a schema file stays valid JSON Schema; such a validator
checks structure only, not the types, ranges and codes above.
