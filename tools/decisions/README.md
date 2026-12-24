# decisions

`split_decisions.py` (D-352): the decisions log as one file per decision,
`docs/decisions/D-<number>.md`. Python 3, standard library only.

```
python3 tools/decisions/split_decisions.py split
python3 tools/decisions/split_decisions.py verify --old <file or REVISION:PATH>
```

- `split` moves every entry still in `docs/decisions.md` into its file, bytes
  unchanged, and takes it out of the log. It is idempotent: an entry whose
  file holds the same bytes is only taken out, and one whose file holds other
  bytes stops it before anything is written. A branch that added its entry to
  `docs/decisions.md` before the split moves it with this command.
- `verify` puts the files back together in number order and prints the diff
  with the entries of an old `docs/decisions.md`, also in number order. It is
  empty, and the exit status 0, when they agree.

Tested by `ctest --preset dev -R scada-check-decisions-test`
(`tools/check/tests/decisions_test.py`). The check that keeps the files in
form is `decisions` of the `check` target (`tools/check/README.md`).
