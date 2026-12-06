# libscada-confcommit-tag

The reports of an apply as the tag database holds them (configuration
schemas contract 12.5, 13.5; tag database contract 11.4): `TagReportSource`,
the source the observer of `libscada-confcommit` reads on a unit. It is a
library of its own so that `libscada-confcommit`, its recovery and its unit
tests need no tag library. Decision D-210.

## What it does

- `tag_reports.h`: `TagReportSource` observes the generation now current
  through `scada_tag_observe`, read-only. It creates no file, takes no lock
  and writes nothing to shared memory.
  - `generation_hash` is the header's `config_hash`, or none with no
    generation.
  - `read` gives `sys.proc.<process>.config_id` and `config_state`. A value
    counts only if it reads without error, with the tag's type, and not BAD,
    so a dead owner's last value is no report.
  - The pair is read as #289 asks (`src/consistent_reading.h`, D-232): the
    id, the state, then the id again. Two equal non-zero ids with equal
    change counts give the pair; no id at either read gives the state
    alone; anything else is read again, at most 3 times, then nothing ("not
    yet").
  - `processes` reads a version's `tag-set.json` with the tag library's
    parser and bounds.
  - A generation change is followed at the next call: the context is
    detached, observed again and its handles resolved again.

## Interfaces

- Public header in `include/scada/confcommit/`, namespace
  `scada::confcommit`.
- Links `libscada-confcommit` and `libscada-tag`. Linked by
  `libscada-confctl`. `scada-tagd` and `libscada-driver` never link it (the
  link checks of the top-level `CMakeLists.txt`).

## How to use it

```cpp
#include "scada/confcommit/tag_reports.h"

scada::confcommit::TagReportSource reports;  // the unit's tag database
auto observed = scada::confcommit::observe_apply(
    store, lock, reports, scada::confcommit::system_observer_clock(), setup,
    owner);
```

## How to test it

```
ctest --preset dev -R scada-confcommit-tag
```

The test runs a real generation in the test process (a `GenerationHost` as
`scada-tagd`) and has processes report through the C interface.
