# libscada-confstore

The version store of the configuration (configuration schemas contract 13.2,
13.4, 13.5): its names, the files `scada-conf` writes beside the versions, and
reading the active version. It links `libscada-common` only, so that
`scada-tagd` and the drivers can read the store without linking the validator
`libscada-conf` (decision D-190).

## What it does

- `layout.h`: the names under `/var/lib/scada/conf/` and of a version
  (`<n>`, `<n>.tmp`, `<n>.del`, the target `versions/<n>` of `active`).
- `records.h`: `meta.json`, `apply.json` and the `started`, result and
  `switch_back` entries of `history`, each
  written and read in the strict strings-only JSON of `json_strings.h`
  (D-191). The readers take untrusted bytes and refuse a file whole. The
  formats and their bounds: D-194. Each kind keeps its own
  `format_version`: version 2 only for an `apply.json` in
  `reverting_at_boot` or `switched_back` and a `switch_back` line (the
  switch back at boot, configuration schemas 0.16, D-215); every other
  record is written in version 1, as before.
- `store.h`: `Store` opens the store's root once. `open_active` reads the
  link once and opens the version it names once, so that two reads never mix
  versions (13.5). `version_for_generation` chooses, failing closed, the
  version whose expanded files belong to a generation (13.5).
- `lock.h`: the store lock (13.2, "one command at a time"): `flock` on
  `lock` (mode 0600), a bounded wait (60 s by default), and the holder's pid
  and command recorded so that a waiting command can name it (D-195).
- It does not write versions, remove old ones, recover after a power cut or
  observe an apply: those come with the next slice of #102.

## Interfaces

- Public headers in `include/scada/confstore/`, namespace
  `scada::confstore`.
- Uses `Fd`, `Status`, `Result<T>` and `json::Reader`/`Writer` of
  `libscada-common`.
- Configuration schemas contract 13 (version 0.10).

## How to use it

Link the CMake target `scada::confstore`:

```cpp
#include "scada/confstore/store.h"

auto store = scada::confstore::Store::open(
    std::string(scada::confstore::DEFAULT_STORE_ROOT));
if (!store.ok()) { /* no store yet, or no access */ }
scada::confstore::ChoiceReport report;
auto version =
    store.value().version_for_generation(config_hash_hex, report);
// Log report.passed_over; on an error, report.failed names the version.
if (version.ok()) {
    // Read expanded/<process>.json through version.value().dir.
}
```

## How to test it

```
ctest --preset dev -R 'scada-confstore|meta_fuzz|apply_record_fuzz|history_fuzz|lock_holder_fuzz|validator_fuzz'
sudo ctest --preset root -R scada-confstore   # a lock file of another owner
```

The unit test builds stores in temporary directories and needs no root.
The integration test `scada-confstore-lock-test` starts a helper,
`scada-confstore-lock-holder`, that holds the lock in another process, and
kills it to show that a dead holder's lock is free at once.
`fuzz/` holds a fuzz target for each reader; their seed corpora are replayed
as unit tests and fuzzed in the `fuzz` build.
