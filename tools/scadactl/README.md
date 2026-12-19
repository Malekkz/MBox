# scadactl

The local command-line tool (reference section 11.5). It reads the
shared-memory tag database directly, read-only: `status`, `tag list`, `tag
get` and `tag watch`, which never write. Since #102 it also has the config
commands, `config stage`, `config validate`, `config commit`, `config
rollback`, `config history` and `config diff` (root only; below). It is the
seed of
emergency direct mode (reference 11.6), which phase 10 completes; the API
mode of section 11.5 comes with phase 4.

## What it does

`scadactl` opens an observer context of `libscada-tag` (tag database
contract, section 11.4, decision D-42). An observer needs no entry in the tag
set, writes nothing to shared memory and maps every region read-only. Any
number of `scadactl` may run beside the services.

| Command | Shows |
| --- | --- |
| `status` | Generation and state, whether `scada-tagd` is up, whether reading the clocks is a system call, every process (state, liveness and its reason, heartbeat age, timeout, the `down` flag of `scada-tagd`), every owner (process, tag count, `OWNER_DOWN`). No uid and no pid: they identify accounts and processes, and the output may reach readers who should not see them |
| `tag list [<pattern>]` | Every matching tag in name order: type, value, quality, flags, age, owner |
| `tag get <name>` | One tag, one field per line, with source and update times and change count |
| `tag watch <pattern>` | The current value of every matching tag, then each change as its owner writes it, until SIGINT or SIGTERM (or `--count <n>` changes) |

Output is for a person by default and JSON with `--json`: one document for
`status`, `tag list` and `tag get`, one document per line for `tag watch`.
`scadactl --help` documents every command, option, mark and exit code.

Bad and stale values are marked in both forms:

| | Text | JSON |
| --- | --- | --- |
| BAD (OWNER_DOWN included), or no value could be read | `!` in the first column | `"bad": true` |
| UNCERTAIN, or GOOD with a flag other than RESTORED and LOCAL_TIME (STALE, COMM_FAIL, SUBSTITUTED, TEST, ...) | `~` in the first column | `"attention": true`; also `"stale": true` for STALE |
| No value (never written, owner missing) | value `-`, age `-` | `"value": null`, `"age_ns": null` |

In `status`, a process or owner that is down starts with `!`.

Every JSON document has `"schema": 1`; the number goes up when a field is
removed or changes its meaning, not when one is added. A time that is not
there (`source_time_ns`, `update_time_ns`, `age_ns`) is `null`. A FLOAT64
that is not finite is the string `"nan"`, `"inf"` or `"-inf"`, as JSON has
no number for it. A `change` line of `tag watch` has no `update_time_ns`
and no `change_count`: the change ring does not hold them; a `now` line
has both.

When `scada-tagd` is down, `tag list` and `tag get` start with `! scada-tagd
down: liveness is still checked; TAGD FLAG is not updated` and carry
`"tagd_down": true` in JSON, and `tag watch` writes such a line (or
`{"event":"tagd","down":...}`) when it goes down or comes back. The marks
stay right: every reader judges each process itself (contract 10.1), so a
dead owner still gives OWNER_DOWN. What stops is the `down` flag that
`scada-tagd` keeps (`TAGD FLAG` in `status`, `"marked_down"` in JSON), and
no new generation is made.

The exit code is 0 when the command ran, also when `scada-tagd` is down or
every tag is BAD: the output says so. It is 1 for an error, including
output that cannot be written (a closed pipe with SIGPIPE ignored, a full
disk) and a change ring that does not match the database, and 2 for wrong
arguments.

Nothing read from a generation that was retired meanwhile is shown.
`scadactl` calls `scada_tag_status` after it reads and before it shows
anything (contract 11.4): `tag list` and `tag get` read again from the new
generation, and `tag watch` drops what it held, observes again, prints a
`generation` line and starts over.

Text from shared memory is input: names and string values are escaped so
that a terminal shows them and does nothing else (control characters,
C1 controls and direction overrides become `\xNN` or `\uNNNN`), and so
that JSON stays valid (bytes that are not UTF-8 become U+FFFD).

`tag watch` subscribes to the change ring of every owner of a matching tag
before it reads the tags, so that nothing between the two is lost. After a
gap it prints a `gap` line with the reason, reads that owner's tags again
and drops any later change older than what it read (contract 8.3). It
waits at most a second at a time and calls `scada_tag_status` before it
shows what it took from the rings; on a generation change it closes its
subscriptions, detaches, observes again and starts over, and a stop
signal ends it while it waits for the new generation. It takes at most
1024 results from one ring before it shows them and looks at the
generation again, so a fast owner cannot hold up that check. An entry
that is no valid change is skipped; a ring that cannot be read at all
(its capacity is not that of the owner table) ends the watch with exit
code 1.

## The config commands

`scadactl config stage <dir>` copies an operator's tree into the
configuration store's `staging/`, replacing what was staged; any entry stage
1 refuses (a link, a hard link, anything that is not a regular file or a
directory, a tree over its limits) refuses the whole tree with nothing
copied. `scadactl config validate` validates `staging/` in the validation
child and runs each protocol's check on the result, writing nothing in the
store. Both are `libscada-confctl`'s (configuration schemas 13, decision
D-208); `scadactl --help` gives the longest each can hold the store's locks,
computed from the limits of the build.

`scadactl config commit` validates `staging/` the same way, says what the
commit does (a reload or a restart of the data plane; for a restart each
output it removes, with its `on_shutdown` action in the active version; the
processes not installed) and asks `y`/`yes` on the terminal,
then the comment; `--confirm` and `--comment <text>` give them instead, and
`--json` needs both. It copies `staging/` into the new version checking that
the bytes are the ones validated, makes the version active and observes its
apply for up to 30 s. A Ctrl-C, SIGTERM or SIGHUP (an ssh connection that
drops) before the commit commits nothing; after it, it ends the observation
and records the apply `incomplete` (decision D-210). Ctrl-Z at a question
stops the command with the store lock held, so other config commands wait
until it goes on.

`scadactl config rollback [<version>]` makes a new version whose tree equals
that of `<version>`, committed as `commit` does: validated again through
each protocol's check of today, a question that names the restored
version and, if `scada-tagd` refused it at boot, when and why (or
`--confirm`), the comment as for `commit`, and its apply observed. Without `<version>` it
restores the version that was active before the current one, as the
history's last change of `active` gives it; after a switch back at boot,
that is the version that ran before it. Once rotation has dropped that
change, it restores the active version's parent as its commit recorded
it, and says so. It refuses with exit 2, writing
nothing, a version no longer in the store, the active version, and a
version with the active configuration, the same `config_id` (decision
D-225). `staging/` is not touched.

`scadactl config history [--limit <n>]` prints the history, newest first:
each version with its time (UTC), author, origin, comment and the result of
its apply, and each switch back at boot. `--limit` shows the newest `n`
items; `--json` gives one document. It writes nothing.

`scadactl config diff` compares `staging/` (new) against the active version
(old); `scadactl config diff <old> <new>` compares two stored versions
(decision D-299). Only the raw trees are compared, never the expanded files.
It prints each side with its `config_id` and number of files, the files
that differ in byte order of their paths (`changed`, `added`, `removed`),
the counts, and then a unified diff of each with 3 lines of context;
`--files` stops after the counts. Equal `config_id`s print `no
differences`. With no active version every staged file is `added`.

- A file holding invalid UTF-8, a NUL or another control character but
  tab, LF and CR is shown as `not text`, with its sizes and SHA-256: no
  raw control byte of a staged file reaches the terminal. A CR is shown as
  `^M`, and an invisible or reordering character (a bidirectional
  override, a zero-width space, ...) as its escape, `\u202E`, as the
  diagnostics show it (D-110); JSON writes it as a `\u` escape.
- A change of CRLF against LF alone reads `line ends only (CRLF/LF)`.
- Lines are shown only for files of at most 1 MiB on both sides, with at
  most 2,000 changed lines, until the differences shown reach 4 MiB in
  all, and while the command's work budget for line differences lasts
  (about 2 s). Past each bound the file is listed with the reason; past
  the first two also with its sizes and SHA-256.
- `--json` gives one document, with `"identical"` true or false.

It takes the store lock as `history` does, reads and compares both trees
under it, and prints after releasing it. It runs no recovery and writes
nothing. It holds the lock for about 0.02 s per MiB of both trees
together, plus at most about 2 s of line differences: measured on x86-64,
10.5 to 11.2 s for two trees of 255 MiB, the limit, and about 1 s for two
of 32 MiB. Each byte is hashed for `config_id`, for its file's SHA-256 and,
if its file differs, again when it is read back. Memory that runs out
fails the command with `out of memory`, exit 1.

## Who may run it

For the tag database commands: a member of the group `scada`, or root.
Anyone else gets `no permission to read the tag database`.

For the config commands: root only, never set-user-id (check C-1 of D-208);
anyone else gets exit 2 before anything is opened. Nothing is taken from the
environment, so under sudo the author of a change is root.

Membership of `scada` means unaudited read access to every tag: these reads
are recorded nowhere. It also allows creating files in the generation
directory and locking the `proc` region of a process, which can keep that
process from attaching. `scadactl` does neither; the power belongs to the
group, not to this tool. See `docs/install.md`, section 8.

## How to run it

```
scadactl status
scadactl tag list 'plant.*'
scadactl tag get plant.pump1.speed
scadactl --json tag watch 'plant.pump1.*'
scadactl --base-dir /tmp/db --tagd-uid 1000 status   # a database of a test
sudo scadactl config stage /home/op/tree
sudo scadactl config validate
sudo scadactl config commit --comment 'ana: pump 2 limits'
sudo scadactl --json config commit --confirm --comment 'ana: pump 2 limits'
sudo scadactl config rollback --comment 'ana: pump 2 trips since version 14'
sudo scadactl config rollback 12 --confirm --comment 'ana: back to the March limits'
sudo scadactl config history --limit 10
sudo scadactl config diff
sudo scadactl --json config diff 12 14 --files
```

Exit codes: 0 success, 1 error (no database, no such tag, no access; for
the config commands, a refused tree or a failure), 2 wrong arguments (and,
for the config commands, a caller that is not root).

`config diff` gives 0 whether or not the trees differ (scripts read
`identical` from `--json`), 1 a failure (a damaged store or tree, the store
lock busy, output failed), 2 refused before any tree is read (not root, a
version not in the store, nothing staged in the first form).

`config commit` and `config rollback` have their own (D-210, D-225):

| Exit | Meaning |
|---|---|
| 0 | `applied`, or `late`, with the time taken |
| 1 | `failed` (a process refused it, or `scada-tagd` refused the tag set and `active` went back), or refused or failed before `active` moved: nothing committed |
| 2 | refused before any work: not root, not confirmed (no, no answer within 5 min, end of input, Ctrl-C), no comment (or only spaces and tabs), `--json` without `--confirm` and `--comment`; for a rollback also a version that cannot be restored (above) |
| 3 | `incomplete`: committed and active, not applied by every running service within 30 s. Also a commit whose apply could not be observed (`--json` outcome `unobserved`, with the version and the reason): the next config command observes it |

A commit that keeps the tag set is a reload: the running services, and
`scada-tagd`, report it at once. A commit that changes the tag set is a
generation change: `scada-tagd` builds the new generation while it runs and
the services move to it (D-228). If `scada-tagd` refuses the tag set, it
keeps the running generation, `active` goes back and the commit ends with 1.

## Structure

`libscadactl` holds all logic; `src/main.cpp` only hands it the arguments.

| File | Content |
| --- | --- |
| `arguments.h` | The command line and the help text |
| `pattern.h` | Tag-name globs: `*` any characters, dots included; `?` one |
| `format.h` | Values, qualities, flags, ages, times; terminal-safe and JSON text |
| `view.h` | What is shown, as plain rows, and both output forms |
| `database.h` | The observer context: find, read, status, observe again |
| `watch.h` | `tag watch` |
| `scadactl.h` | `run`: the whole command; the config commands go to `libscada-confctl` |

## How to test it

```
ctest --preset dev -R scadactl-unit-test
ctest --preset dev -R scadactl-integration-test
```

- `scadactl-unit-test`: the command line, every refusal of it and the help
  text (`Arguments.*`); patterns (`TagPattern.*`); values of every type,
  marks (every flag), flags, ages, times, terminal-safe and JSON text, with
  control characters, C1 controls, direction overrides, surrogates and
  overlong forms (`Format.*`); both forms of every table, detail, watch,
  gap and generation line, the JSON schema field and null times, and the
  error messages (`TagTable.*`, `TagJson.*`, `Status.*`, `Watch.*` and
  others in `view_test.cpp`); a failing output stream (`Output.*`).
- `scadactl-integration-test` (in `tests/integration/`) starts `scadactl`
  as a program against real `scada-tagd`, peer and `scada-sim` processes:
  help, no database, `status` with a process up and one missing, `tag
  list` and `tag get` of values that are BAD, `tag watch` of `scada-sim`
  in both forms with BAD, UNCERTAIN and STALE values and their age, a stop
  by SIGINT, a generation change, a pattern that matches nothing, a change
  ring whose capacity does not match (the watch ends with exit 1), and
  output that cannot be written (a pipe whose reader is gone with SIGPIPE
  blocked, `/dev/full`, a closed standard output: exit 1).
- `scada-sim` is the writer for `tag watch`, as the acceptance of issue
  #19 asks: its `check` pattern stores at the n-th write quality n % 3 and
  flags n & 0x0FDF, so GOOD, UNCERTAIN, BAD and STALE all come.
