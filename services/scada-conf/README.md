# scada-conf

The configuration program of configuration schemas section 13: a thin
executable over `libscada-conf`. It is installed in libexec
(`usr/lib/scada/scada-conf`).

## What it does

In this slice (102c-5) it has one mode: the validation child of 13.1
(decision D-205).

```
scada-conf --validate-child <process>=<uid> ...
```

`scada-conf` starts it as `scada-check`, with the staged tree as descriptor 3
and the uids of the service users as arguments. It runs stages 1 to 6, writes
its framed stream to standard output, and exits:
- 0: accepted;
- 1: refused;
- 2: it could not run, with a line on standard error.

Any other use exits 2 with a usage line. The commit path, `--recover` and
`--observe` come in 102d and 102e.

`main()` only checks the mode and calls `scada::conf::validation_child_main`.

## How to run it

It is not run by hand: `validate_in_child` (libscada-conf) runs it.

## How to test it

```
ctest --preset dev -R 'scada-conf-validation-child'
sudo ctest --preset root -R 'scada-conf-validation-child'
ctest --preset perf -R 'scada-conf-validation-child-memory'
```
