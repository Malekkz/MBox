# Conformance corpus of the configuration schemas contract

The corpus of contract section 14 (`docs/contracts/config-schemas.md`). Each
directory is one case:

| Path | Content |
| --- | --- |
| `<case>/tree/` | The configuration tree, as it would be committed. |
| `<case>/expected` | The diagnostics the tree must give, one per line, in the order of contract section 1.4: `<file>:<line>:<column>: <code>`. Lines that start with `#` are comments. A case whose list is empty is a valid tree with no warning. |
| `<case>/expanded` | Optional, for a valid tree: its expanded devices and points (contract 14, test 6), one per line in the order of expansion: `<device>: {<keys>}`, then `<device>.<point>: {<keys>}`, values in flow style as their text. |
| `<case>/tag-set` | Optional, for a valid tree: its tag set (contract 12; tests 1 and 13) on the corpus's fixed uid table, `scada-<process>` from uid 900 in the order of 12.2 (`../tag_set_cases.h`), one line per part, sorted: `heartbeat_check_ms`, then `process`, `owner`, `queue` and `tag` lines in the form of `tag_set_lines`. |
| `<case>/config-hash` | Optional, for a valid tree: the `config_hash` of that tag set, 64 lower-case hexadecimal digits. |
| `<case>/names` | Optional, for a valid tree: its map of generated names (contract 12.3; test 14) on the same unit, one line per owner or queue name in name order, `<name> <kind> <of>`, then ` on <protocol>` when it has one; `<kind>` is `process`, `channel`, `task` or `scan`. The runner also checks that the map lists exactly the tag set's owners and queues. |
| `<case>/expanded-files/` | Optional, for a valid tree: its expanded files (contract 13.3; test 21), validated offline, one `<process>.json` per process that gets one and no other file, each byte for byte with the value of `writer` replaced by `*` so that the pin does not change with the build. Every valid case, pinned or not, is also read back and compared with the configuration in memory, field for field, and written again to the same text. |
| `<case>/same-hash-as`, `<case>/other-hash-than` | Optional, for a valid tree (test 13): the name of another case whose `config_hash` on the unit is equal to this one's, or differs from it. The runner computes both hashes, so the relation holds whatever is pinned. |
| `<case>/same-names-as` | Optional, for a valid tree (test 14): the name of another case, then the owner and queue names this case adds, removes or renames, one per line. Every other line of the two maps of generated names is the same, and every listed name does change: it is in one map only, or its line differs. |

Lines that start with `#` are comments in each of these files.

The runner's own checks are tested: `../corpus_broken/` holds a case for each way a relation or a pin can be wrong, which `Corpus.ABrokenRelationOrPinFailsTheRun` expects to fail. This corpus run does not read it.

Errors are listed when the tree has any; otherwise its warnings. Messages are
not pinned here; the unit tests check them.

Case names start with the stage that gives their codes (`s1-` for stage 1),
so that a case stays valid when later stages are added: a tree whose errors
are in stage 1 never reaches stage 2. The `s6-` cases are stage 6, the tag
set (#101): one tree per code of 10.10 that a tree in git can give (test 2),
the `s6-hash-` cases and `s6-ring-sizes` (test 13), the `s6-names-`
cases (test 14), and `s6-io-simulator-defaults`, the types of `io` points
without `value_type` (D-361). The codes of stage 6 that need the unit's user database
(CF-1005) or a test hook (CF-1004, CF-1006), and CF-1007, which a tree only
reaches past CF-1009 (126 command queues a driver), are unit tests in
`../tag_set_builder_test.cpp` (decision D-165).

Cases that git cannot hold (a symbolic link, a FIFO, a socket, a file of
8 MiB, a tree of 20,000 files) are unit tests in `../tree_scan_test.cpp`,
which build the tree in a temporary directory.

`scada-conf-corpus-test` runs every case, in an executable of its own with
its own time limit: `ctest --preset dev -R scada-conf-corpus`.
