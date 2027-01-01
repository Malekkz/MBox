# Installing the staged tree by hand

This installs a build on a test machine without a package. No package format
is chosen yet (reference 14.1 and 19.1); packaging will be a thin layer over
the same tree.

The test machine needs 64-bit Linux with systemd 250 or newer, the same
architecture as the build, and a C++ runtime library at least as new as the
one of the build machine. All commands on the test machine run as root.

A configuration commit needs about 1 GiB of free memory: validation runs in
a child process, and the child's and `scada-conf`'s peaks together reach
897 MiB on the largest tree the limits allow (decision D-205).

## 1. Build the staged tree

On the build machine:

```
cmake --preset release
cmake --build --preset release
ctest --preset release
cmake --install build/release --prefix stage
```

For ARM64 use the preset `release-arm64` and `build/release-arm64`.

`stage/` is now an image of the paths the software owns on the target
(reference 4.4):

| Path under `stage/` | Content |
| --- | --- |
| `usr/bin/` | Service executables |
| `usr/lib/scada/` | `scada-conf`, the configuration program the boot oneshots run |
| `usr/share/scada/initial-tree/` | The tree committed as version 1 at a unit's first start |
| `usr/share/scada/web/` | Web app static files (empty for now) |
| `usr/share/doc/scada/` | Licence report and software bill of materials |
| `usr/lib/systemd/system/` | One systemd unit per service, and the units of the boot oneshots `scada-conf-recover` and `scada-conf-observe` |
| `usr/lib/sysusers.d/` | The `scada` group, the user `scada-check`, and one system user per process of configuration schemas 12.2, also of services built in later phases |
| `usr/lib/tmpfiles.d/` | Directories created at every boot: `/run/scada`, `/var/lib/scada/conf`, `/dev/shm/scada` |
| `etc/scada/` | Active configuration (empty for now) |
| `var/lib/scada/{config-history,hist,journal,retain}/` | Runtime data (empty) |

`/run/scada` and `/dev/shm/scada` are on memory-backed filesystems and are
not in the tree. Both are created at every boot, as is the root of the
configuration store, `/var/lib/scada/conf`: `/run/scada` and
`/var/lib/scada/conf` from `usr/lib/tmpfiles.d/scada.conf`,
`/dev/shm/scada` from `usr/lib/tmpfiles.d/scada-tagd.conf`.

### Serial ports of the drivers

A driver opens a serial port (a Modbus `rtu` channel) as its own user,
which is in no group that owns serial devices. Name the group that owns
the target's serial ports at configure time:

```
cmake --preset release -DSCADA_SERIAL_GROUP=<group>
```

`<group>` is the group of the device files, as `ls -l /dev/<port>` shows it
on the target. The build then installs
`usr/lib/systemd/system/scada-drv-.service.d/serial.conf`, which gives that
group to every unit `scada-drv-<protocol>.service` besides its own groups.
The name must be 1 to 31 characters: lower-case letters, digits, `_` and
`-`, not starting with a digit or `-`; configure fails on anything else.
The option is empty by default, and the tree then has no such file.

The group must already exist on the target: the build does not create
it, and a unit whose `SupplementaryGroups=` names a group the target
cannot resolve does not start (systemd exit status 216/GROUP), so every
driver would stay down.

A supplementary group gives the drivers every device that group owns, not
only the ports they use. Name a group that owns the serial ports and
nothing else; where the target's serial group also owns other devices
(modems, consoles), create a group for the drivers' ports and give it the
ports with a udev rule of the site, one port or more, before naming it
here.

After step 4, `systemctl show -p SupplementaryGroups scada-drv-modbus`
lists `scada` and the group. A driver that may not open its port logs each
failed open as `driver-connection-refused` with
`REASON="no access (install option SCADA_SERIAL_GROUP)"`, and the
channel's devices stay CONNECTING.

A USB serial adapter holds the bytes it receives until its buffer fills or
its latency timer runs out; on an FTDI adapter the timer is 16 ms by
default. At each open the driver asks the port for low latency
(`ASYNC_LOW_LATENCY`), which the Linux FTDI driver takes as a 1 ms timer;
an adapter whose kernel driver has no such setting keeps its own timer.
Each answer's deadline has a margin of at least 20 ms for this buffering
(driver interface contract 7.1), so a 16 ms timer fails no answer, but it
delays every answer and with it the poll cycle. While the driver runs,
`/sys/bus/usb-serial/devices/<port>/latency_timer` (for example
`ttyUSB0`) reads 1 when the setting was taken. An adapter that keeps a
longer timer is set on the target, outside this build.

Keep devices whose reads clear flags (a `side_effect` range of CS `read:`:
latched alarms, event counters, a FIFO read pointer) off plain serial
lines where those flags matter; put them on `tcp`, or behind a gateway
(`rtu_over_tcp`). When such a read times out the driver cannot tell
whether the device answered and cleared its flags: on `tcp` and
`rtu_over_tcp` it closes the connection, so that no late request reaches
the device (driver interface contract 7.3, decision D-322), and the range
is read again on the new one. A serial line has nothing to close. On
every framing the flags of a timed-out read, or of a read whose answer
was broken, may be lost; each loss is logged as `driver-side-effect-lost`
with the device, table and addresses. A rise in that record means the
device answers too slowly for its `timeout`, or the line is noisy.

A dead clear-on-read device behind a gateway that stays silent, rather
than answering exception 0B, makes the driver reconnect to the gateway at
each poll of the range, and every unit behind it sees the reconnect, until
the device is demoted (`demote_after` failed requests). A demoted device
is only probed, never on that range, so the reconnects stop until it
answers again. Set `demote_after` low for such a device, or configure the
gateway to answer 0B for a unit that does not respond.

### The drivers' records and journald's rate limit

journald drops a unit's records past its rate limit, by default 10,000 in
30 s per unit (`RateLimitIntervalSec=` and `RateLimitBurst=` in
`journald.conf`), and the process that logs them sees no error. A
driver's device, channel and exception records stay under it (driver
interface contract 11.3, decision D-314): a driver process logs at most 750 of them per 10 s, shared out
over its channels, at least one per channel, so at most 4 windows' worth
in any 30 s. With at most 750 channels in one driver that is at most
3,000 records in 30 s, 30 % of the default limit; with the default 300
channels, 2,400, 24 %; with 1,000 channels, the most `limits.max_channels`
allows, 4,000, 40 %. A stop adds one `driver-held-at-stop` record per
channel. Records over the budget are delayed, not lost: the status tags
are current at once, and the journal can lag by minutes on a channel with
many failing devices (about 41 min for 247 devices demoted at once at one
record per 10 s).

Each driver unit (`scada-drv-<protocol>.service`) pins journald's limit
to that default, `LogRateLimitIntervalSec=30s` and
`LogRateLimitBurst=10000` (D-314), so that a site's `journald.conf` does
not change it; no other unit but `scada-io`'s sets it (below), and the
install layout test checks both. To change it for a driver, add a drop-in under
`/etc/systemd/system/scada-drv-<protocol>.service.d/`:

- Lowering it below what a driver may log (up to 4,000 records in 30 s at
  1,000 channels, plus one record per channel at a stop or reload, plus
  the main thread's own records) lets journald drop a busy driver's
  records, and with them unrelated records of the same unit: the stop's
  own records, a reload's, a stall's, and the fail-safe journal's.
  Nothing tells the driver; `log_dropped` does not count them. The status
  tags stay correct.
- Raising it changes nothing in what a driver logs: the driver's own budget
  bounds it, not journald. It lets another source in the same unit (a
  library writing to standard error) take more of the journal.
- Disabling it (`LogRateLimitIntervalSec=0` or `LogRateLimitBurst=0`)
  removes journald's protection of the journal against that unit; the
  driver's budget still bounds the records this section counts, so the
  journal grows no faster from them.

### The local I/O process: scada-io and its stop step

`scada-io` (process `io`), its stop step `scada-io-safe` and their unit are
installed together, never one without the others (decision D-305, D-414):
`/usr/bin/scada-io`, `/usr/lib/scada/scada-io-safe`, which only the unit
runs, and `scada-io.service` with three drop-ins in
`scada-io.service.d/`:

| Drop-in | Settings | Why |
|---|---|---|
| `stop.conf` | `TimeoutStopSec=20s`, `KillMode=mixed`, `ExecStopPost=/usr/lib/scada/scada-io-safe --store /var/lib/scada/conf --runtime-dir /run/scada-io` | The stop writes the outputs' safe values, joins its helpers and drains its journal in at most about 18.1 s (D-359); then the stop step writes each output's `on_shutdown` value and releases the lines (driver interface contract 13.4, D-354) |
| `runtime.conf` | `RuntimeDirectory=scada-io`, mode 0750, `RuntimeDirectoryPreserve=restart` | `scada-io` records there the configuration it serves, for the step; kept across a restart after a crash |
| `environment.conf` | `MALLOC_ARENA_MAX=1` | The memory-lock limit was sized so (D-312) |

**How the two timeouts apply.** `scada-io-safe` runs as the unit's
`ExecStopPost=` after every stop of `scada-io`: an orderly stop, a crash or
kill (SIGKILL included), and a failed start. systemd gives it a fresh
`TimeoutStopSec` window (20 s) once the main process has ended, and sends
it SIGTERM, then SIGKILL, if it exceeds that window. `scada-io-safe` bounds
itself at 5 s, well inside it. The main process's own stop has the first
window of 20 s: SIGTERM, then SIGKILL at its end.

**Between a crash and the stop step** the outputs hold no promised level.
When `scada-io` dies, the kernel releases its line requests, and each line
is at whatever level the controller or the board's pull gives a released
line (configuration schemas B.4) until `scada-io-safe` requests it and
writes its `on_shutdown` value, or until `scada-io` starts again. Size the
board's pulls for that interval: it is the main stop's time plus up to the
step's 5 s.

A main process stuck in an uninterruptible kernel wait is not ended by
SIGKILL either. systemd then goes on to `ExecStopPost=` while that process
still holds its lines, and `scada-io-safe` meets them with `EBUSY` retries
within its 5 s (D-359). A stop step that fails or times out leaves the
unit failed, and the outputs at whatever level the main stop left them;
`journalctl -u scada-io` shows why.

The unit's limits come from the table in `cmake/ScadaUnitLimits.cmake`:
`LimitRTPRIO=98` (the top of `realtime.io_priority`), `LimitMEMLOCK=301989888`
(288 MiB, D-312) and `LimitNOFILE=65536` (one descriptor for each gpio
output, D-411). Its journald limit is its own, `LogRateLimitIntervalSec=30s`
and `LogRateLimitBurst=150000`: a reopen of every output of the largest
tree logs up to four fail-safe records for each, 72,000 records in about
14 s (D-399), and the limit is twice that. Do not lower it: journald would
drop fail-safe records, and nothing would tell `scada-io`. What the burst
costs elsewhere:

- **Journal space.** A burst is roughly 20 to 70 MB of journal. Size
  journald's `SystemMaxUse=` (a persistent journal) or `RuntimeMaxUse=` (a
  volatile one in `/run`) for it, above all a volatile journal on a small
  tmpfs, where it would push out older records.
- **A slow journald.** If journald falls behind, `scada-io`'s logger (not a
  real-time thread) waits, and the fail-safe journal's queue drops records
  and counts them (`log_dropped`, D-399); the scan is not held up.
- **Forwarders.** A syslog daemon or a remote forwarder that reads the
  journal has rate limits of its own; size them for the same burst, or
  they drop the records the journal kept.

**Too many descriptors for the limit** (decision D-415). At its start
`scada-io` raises its soft descriptor limit to the hard one, and admits each
configuration only if the most descriptors it would hold fit: one per gpio
output and per gpio input request, one per iio point, 17 per command
source, and a fixed set. If the first configuration does not fit, it logs
`io-files-short` with ESTIMATE and LIMIT and exits with status 5, which the
unit's `RestartPreventExitStatus=5` keeps systemd from restarting; the stop
step still runs once. Raise `LimitNOFILE` in a drop-in, or split the tree.
A later version that does not fit is refused and the running one stays
(at a generation change, every output takes its `on_shutdown` and
`scada-io` waits for the next version). `scada-conf`'s check warns of such
a tree with CW-1015, against the limit this build installs (65,536), not
against a drop-in.

**Locked memory near the limit.** `scada-io` logs
`io-memory-lock-near-limit` (LOCKED_KIB, LIMIT_KIB) once when its locked
memory reaches 75 % of `LimitMEMLOCK`, at its start or after a
configuration change, and again only after it fell below 70 %. A tree with
many more outputs needs a larger limit (D-312).

**The device groups.** `scada-io` runs as its own user. Name the groups
that own the target's GPIO character devices (`/dev/gpiochip*`) and IIO
devices at configure time, and each becomes a supplementary group of the
unit through its own drop-in:

```
cmake --preset release -DSCADA_GPIO_GROUP=<group> -DSCADA_IIO_GROUP=<group>
```

Empty, the default: no drop-in, and `scada-io` opens only what its own
user and groups may. The unit restricts no device, so no `DeviceAllow=`
is needed.

A drop-in of your own must keep those devices reachable. The install
layout test refuses a unit that breaks one of these rules (D-415):

- No `PrivateDevices=yes`: it gives the service a private `/dev` with no
  `gpiochip` or IIO nodes, which `DeviceAllow=` cannot bring back.
- No `ProtectKernelTunables=yes`: it makes `/sys` read-only, and an IIO
  device is written through sysfs.
- Any `DeviceAllow=` line turns systemd's device allow-list on, even under
  `DevicePolicy=auto`, as `DevicePolicy=closed` or `strict` does. With any
  of them, add both lines:

  ```
  DeviceAllow=char-gpiochip rw
  DeviceAllow=char-iio rw
  ```

  Keep the `DeviceAllow=` lines in one drop-in. An empty `DeviceAllow=`
  line empties the list before it. systemd reads these values in any case:
  `PrivateDevices=Yes` is refused like `yes`.

#### Required for a real-time unit: the kernel setting for locked pages

`scada-io` locks its memory, and its scan takes no page fault only if
compaction does not move locked pages: `vm.compact_unevictable_allowed=0`
(decision D-357). The setting applies to the whole device, so the tree
ships it and does not apply it (the product owner's decision of
2026-12-31): `/usr/share/scada/sysctl.d/50-scada-io.conf`. Enabling it is
a required step of the install:

```
sudo install -m 0644 /usr/share/scada/sysctl.d/50-scada-io.conf /etc/sysctl.d/
sudo sysctl --system
sysctl vm.compact_unevictable_allowed   # must print 0
```

This step is required on every unit that runs `scada-io`. Until the
setting is in force `scada-io` logs the WARNING `io-locked-pages-movable`
at every start, and conformance test 3's bound of 0 minor faults in the
scan thread holds only with it: without it, compaction may move a locked
page and the scan takes a fault, late by its cost.

An image builder may install it where systemd applies it at every boot
instead, with the build option `SCADA_INSTALL_SYSCTL`, off by default:

```
cmake --preset release -DSCADA_INSTALL_SYSCTL=ON
```

It is then installed in `usr/lib/sysctl.d/` (`SCADA_INSTALL_SYSCTLDIR`)
and not under `usr/share/scada/`.

## 2. Copy it to the test machine

```
tar -C stage -cf scada-stage.tar .
```

Transfer `scada-stage.tar`, then on the test machine:

```
tar -C / -xf scada-stage.tar --no-same-owner --no-overwrite-dir
systemd-sysusers
systemd-tmpfiles --create scada.conf scada-tagd.conf
systemctl daemon-reload
```

`--no-same-owner` makes every file owned by root. `--no-overwrite-dir` keeps
the permissions of directories that already exist, such as `/usr`.
`systemd-sysusers` creates the group, `scada-check` and the users of every
process, also of services not built yet: the first commit looks up each
one's uid.
`systemd-tmpfiles` creates `/run/scada`, the root of the configuration store
`/var/lib/scada/conf` and `/dev/shm/scada` now; after a reboot systemd
creates them by itself.

## 3. Check the units

```
systemd-analyze verify scada-hello.service scada-tagd.service \
    scada-conf-recover.service scada-conf-observe.service
```

It must print nothing and exit with code 0.

## 4. Start the service and see it report ready

A machine set up with an earlier version of this guide has a drop-in that
makes `scada-tagd` read an interim tag-set file. Remove it first; it would
still override the unit's command line:

```
rm -f /etc/systemd/system/scada-tagd.service.d/interim-tag-set.conf
rm -rf /var/lib/scada/interim
systemctl daemon-reload
```

Then enable the boot oneshots of the configuration store. This step is
required: without them a commit or a switch back that a power cut cut short
is never finished, and a version `scada-tagd` refuses at boot is never
switched back. The tree ships a preset that enables both,
`/usr/lib/systemd/system-preset/50-scada.preset`; apply it, then recover
the store and start the service:

```
systemctl preset scada-conf-recover.service scada-conf-observe.service
systemctl is-enabled scada-conf-recover.service scada-conf-observe.service
systemctl start scada-conf-recover.service
systemctl start scada-hello.service
systemctl status scada-hello.service
```

`systemctl is-enabled` prints `enabled` twice.

`scada-conf-recover.service` runs once per boot, before any service: every
service is ordered after it. Every service but `scada-tagd` is ordered after
`scada-tagd.service` too, without depending on it: at shutdown systemd
stops the services first, then `scada-tagd`, and a restart of `scada-tagd`
restarts no other unit (decision D-297).

Every service, `scada-tagd` included, has one restart limit from the common
unit template (reference 14.4, decision D-321): `RestartSec=5s`,
`StartLimitIntervalSec=600` and `StartLimitBurst=5`. A service that
crashes, stalls or misses its watchdog is started again after 5 s. A
service started five times within 10 min is not started a sixth time and
stays failed while the rest runs; each restart after a crash or a watchdog
stop counts, and so does an operator's own `systemctl start` or `systemctl
restart`. Several manual restarts within 10 min while diagnosing a fault
can therefore leave a unit failed with the same result.
`systemctl status <unit>` then shows it failed, and `systemctl show -p
Result <unit>` prints `Result=start-limit-hit`. Find the cause in
`journalctl -u <unit>`, fix it, and start it again with `systemctl
reset-failed <unit>` and `systemctl start <unit>`. No drop-in may change
the three settings; the install layout test checks that. `scada-tagd`
reports readiness while it waits for a usable version (no `active` yet, or
a store or tag set that cannot be read), with the reason as its status
(`systemctl status scada-tagd` shows it), so a wait never counts against
the limit; it recovers by itself once the store can be read.

An orderly shutdown of the services takes up to about 80 s: the slowest
service's stop (`scada-drv-modbus`, up to 65 s), then `scada-tagd`'s (up
to 15 s), which writes the retained values last. Size a UPS or a
power-fail signal to cover that. A power loss before the end loses only
the retained changes since `scada-tagd`'s last write of them: up to the
retain interval (5 s by default), up to 1 s for a RETAIN_NOW tag (tag
database contract 12). On a machine whose store holds no version yet,
it commits the installed tree `/usr/share/scada/initial-tree/` as version 1
(section 7 shows it). Its start timeout is 880 s; on the minimal tree it
takes a few seconds. Enabled, both oneshots run at every boot.

The unit runs `scada-hello --service`. `systemctl start` returns only after
the service has reported readiness, because the unit is of type `notify`. The status shows `active (running)` and
the user `scada-hello`. `journalctl -u scada-hello.service` shows the line
`Hello from libscada-hello`.

## 5. Hang the main loop and see systemd restart it

`scada-hello` stops feeding the watchdog when it receives `SIGUSR1`:

```
systemctl show -p MainPID -p NRestarts scada-hello.service
systemctl kill --signal=SIGUSR1 scada-hello.service
```

The watchdog interval is 10 s and the restart delay 5 s. Within about 16 s:

```
journalctl -u scada-hello.service -n 20
systemctl show -p MainPID -p NRestarts scada-hello.service
```

The journal shows `Watchdog timeout`, the process killed with `SIGABRT`, and a
new start. `MainPID` has changed and `NRestarts` is one higher.

## 6. Run with a read-only root filesystem

The service writes nothing, and `ProtectSystem=strict` already makes the whole
filesystem read-only for it. To show that it also runs when the root
filesystem itself is read-only:

```
systemctl stop scada-hello.service
mount -o remount,ro /
systemctl start scada-hello.service
systemctl status scada-hello.service
mount -o remount,rw /
```

If the remount is refused because another program holds a file open for
writing, stop that program or boot the machine with `ro` on the kernel command
line.

## 7. Start the tag database daemon

### Prerequisites

These follow from the tag database contract (sections 1, 3.4 and 12):

- Linux 5.16 or newer: wait sets use `futex_waitv`.
- `fs.protected_hardlinks` and `fs.protected_symlinks` are 1
  (`sysctl fs.protected_hardlinks fs.protected_symlinks`). The check that a
  retain file has one name relies on `protected_hardlinks` (contract 12).
  The library opens every region, directory and retain file with
  `O_NOFOLLOW` and does not rely on `protected_symlinks` itself.
- Swap may be on. The library pre-faults every mapping but locks none, so
  the pages of a process that does not lock its memory can be swapped out;
  that delays a read, it does not break one. A real-time service keeps its
  mappings resident with `mlockall` and a `LimitMEMLOCK` sized as below.
- On a unit that runs `scada-io`, `vm.compact_unevictable_allowed` is 0
  (`sysctl vm.compact_unevictable_allowed`; decision D-357). The reason:
  at 1, the kernel's memory compaction moves pages locked with `mlockall`
  as it moves any other page, and a touch by the scan thread while such a
  page is being moved waits for the move and counts as a minor page fault.
  The scan thread's bound of 0 minor faults, which the tests hold it to
  (decisions D-312 and D-357), holds only at 0. The cost: compaction then
  leaves locked memory where it is, so on a fragmented system an
  allocation of many contiguous pages (a huge page, a large buffer of a
  device driver) fails or waits for reclaim more often.
  The kernel's default is 1, or 0 on a kernel built with `PREEMPT_RT`.
  `scada-io` reads the setting once at its start and, if it is 1 and its
  memory is locked, logs the WARNING `io-locked-pages-movable` (driver
  interface contract 11.3); it runs either way. Until the installed
  configuration carries a drop-in for it, set it in a file of
  `/etc/sysctl.d/` by hand.
- On a unit whose `scada-io` drives `gpio` outputs, each output line has a
  pull resistor, on the board or at the actuator's input, to the output's
  safe level (decision D-411). When `scada-io` ends without a clean stop, the
  kernel releases its lines at once, and some controllers turn a released
  line into an input. The line then follows its pull until the stop step
  writes the safe state, and before `scada-io` first starts after a boot.
  Software cannot cover that time.
- Every service unit sets `MemorySwapMax=0` (decision D-297). With cgroup
  v2 and swap accounting, a service's memory is then never swapped out:
  under memory pressure the kernel ends the service and systemd restarts
  it, instead of the service running on slowly from swap. Such a kill
  shows in the journal as the unit failing with result `oom-kill`
  (`systemctl show -p Result <unit>` prints `Result=oom-kill`), followed
  by the restart. A driver that restarts starts afresh: the selections it
  held end, and each device goes through `INITIALISING` and its identity
  check again (driver interface contract 3.5). Without swap accounting
  systemd ignores the setting and the point above applies.
  `cat /sys/fs/cgroup/system.slice/memory.swap.max` prints a value only
  with swap accounting.
- A system call filter (`SystemCallFilter=` or another seccomp filter) must
  allow the calls `libscada-tag` and `scada-tagd` make, by their kernel
  names: `futex`, `futex_waitv`, `mmap`, `munmap`, `madvise`, `flock`,
  `openat`, `close`, `read`, `write`, `fstat` and `newfstatat`, `fchmod`,
  `fchown`, `ftruncate`, `fallocate`, `renameat2` and, on x86-64,
  `renameat`, `unlinkat`, `mkdirat`, `symlinkat`, `readlinkat`,
  `getdents64`, `fsync`, `clock_gettime`, `adjtimex`, `eventfd2`,
  `getpid` and `geteuid`, plus what the C and C++ libraries need for
  threads, memory and the user lookup at attach. A refused raw
  `clock_gettime` leaves the clock check to the source name (contract
  13.1); a refused `adjtimex` makes the age of every retained value
  unknown across a boot. Test a filter with the units before use.
- The time client must keep the kernel's "clock synchronised" status
  (contract 3.4, decision D-301). `scada-tagd` counts the clock as
  synchronised only when that status is set, and the time client of
  reference 12.6 sets it only with its `rtcsync` directive. The tree ships
  that directive in `/usr/share/scada/time-client/scada.conf`. Add this
  line to the time client's own configuration file:

  ```
  include /usr/share/scada/time-client/scada.conf
  ```

  If that configuration has an `rtcfile` directive, remove it: `rtcsync`
  takes its place, and the time client refuses to start with both. Then
  restart the time client and check that it starts and synchronises.

  Without it, every first start of `scada-tagd` in a boot waits the whole
  clock wait (30 s), and every retained value with an age bound restores
  BAD after a reboot. Retained setpoints and modes are among those values.
  After such a reboot they must be entered again, or the process starts
  from their defaults. To check it, start `scada-tagd` after a reboot once
  the time client has synchronised: the journal of that boot must not hold
  `scada-tagd`'s record `clock not synchronised at start`
  (`libs/scada-tagd/README.md`). As root, or as a member of the group
  `systemd-journal`, run this; empty output means it passed (`-q` drops
  the "No entries" line; without those rights the command sees only your
  own journal and passes falsely):

  ```
  journalctl -q -b MESSAGE_ID=06d76e7575f84222a2addbc95ee1fae9
  ```
- `/dev/shm/scada` may be a tmpfs of its own, for a size limit apart from
  the rest of `/dev/shm`. Mount it before `scada-tagd` starts, with owner
  `scada-tagd`, group `scada` and mode 2750, for example:

  ```
  mount -t tmpfs -o nosuid,nodev,noexec,size=256M,mode=2750,uid=$(id -u scada-tagd),gid=$(getent group scada | cut -d: -f3) tmpfs /dev/shm/scada
  ```

  Size it for three generations at once: the current one, a generation
  change in progress, and a generation of another layout version that
  `scada-tagd` keeps while a unit of an older or newer build still runs in
  it (section 10; tag database contract 11.3, decision D-304). A kept
  generation holds all its regions, those of processes that left included,
  until its last process stops or the system reboots.

### Disable system sleep first

The unit must never suspend, hibernate or hybrid-sleep (contract 3.4,
decision D-46): the monotonic clock stops meanwhile, so a write request
could be executed after a resume, later than its requester allowed. These
lines are for the test machine, run as root; they use only systemd, which
this guide requires, and a package will ship the same settings later. Mask
the sleep targets, and tell systemd's sleep configuration to refuse every
form of sleep:

```
systemctl mask sleep.target suspend.target hibernate.target \
    hybrid-sleep.target suspend-then-hibernate.target
mkdir -p /etc/systemd/sleep.conf.d
cat > /etc/systemd/sleep.conf.d/scada.conf <<END
[Sleep]
AllowSuspend=no
AllowHibernation=no
AllowHybridSleep=no
AllowSuspendThenHibernate=no
END
```

`scada-tagd` cannot see this setting. At start it logs, once at INFO, the
sleep states the kernel offers (`/sys/power/state`); that line is expected,
since most kernels offer them even with the targets masked. It logs a
WARNING `the system was suspended` (or `... since boot` at start) with
`SUSPENDED_MS` when it measures that the system slept. A virtual machine that is paused is not seen: its clocks stop
too. Do not pause a virtual machine that runs the unit.

### Size the limits for the reliable queues

A process that consumes reliable queues keeps every file it has mapped under
a queue's name, up to 16 per queue, and a descriptor for each (contract 3.3
and 9.2, decision D-49). A file that was removed keeps its space in
`/dev/shm` while it is mapped. For each service unit, count the queues it
consumes:

- `LimitNOFILE` must cover the descriptors the service uses for itself
  plus 16 per consumed queue.
- `LimitMEMLOCK`, for a real-time service that runs under `mlockall`, must
  cover its regions plus 16 times the size of each consumed queue file.
- `/dev/shm` must hold every region of the generation plus, for each queue,
  up to 16 old files while their consumer keeps them.

A region of another process that a limit keeps from being mapped reads as
missing: its tags read BAD with OWNER_DOWN while the process is up.
`scada_tag_map_status` tells why: `EMFILE` for `LimitNOFILE`, `EAGAIN` or
`ENOMEM` for `LimitMEMLOCK` (tag database contract 3.3).

The installed units take `LimitRTPRIO`, `LimitMEMLOCK` and `LimitNOFILE` from one table,
`cmake/ScadaUnitLimits.cmake` (decision D-297), which also writes
`/usr/share/scada/unit-limits.json` for the configuration checks
(configuration schemas CW-1015; decision D-414).
A service without an entry sets none: it cannot take SCHED_FIFO. Two
services have entries: `scada-io` (`LimitRTPRIO=98`,
`LimitMEMLOCK=301989888`, `LimitNOFILE=65536`) and each driver
(`LimitNOFILE=65536`). A limit raised by a drop-in under
`/etc/systemd/system/<service>.service.d/` is not in `unit-limits.json`.

The units must not set `CPUSchedulingPolicy` or `CPUSchedulingPriority`,
in a drop-in either: each real-time thread raises itself to SCHED_FIFO,
and the other threads run under the normal scheduler (decision D-349).
Each service's main thread puts itself under the normal scheduler first, so
a service started by hand under `chrt` runs the same way (D-360); only
SCHED_IDLE that the user may not leave is kept, with one WARNING.

The size of a queue file is 128 bytes plus its capacity times its record
size (256 bytes for events, 64 for requests, 32 for results). These are
upper bounds: a queue file is replaced only after damage or removal.

### Start it

`scada-tagd` creates the shared-memory tag database from the tag set of
the active configuration version, the `tag-set.json` of the version that
`/var/lib/scada/conf/active` names (configuration schemas contract 13.2,
13.5), which only `scada-conf` writes.
`scada-conf-recover.service` committed the installed tree as version 1 in
section 4: a `system.yaml` with a placeholder unit id (`unconfigured`) and
no channel. Its tag set holds every process that 12.2 puts in each tag set
(`tagd`, `control`, `cmd`, `alarm`, `hist`, `api` and `audit`); the
services this build does not ship are recorded as "not installed" (13.6)
and not waited for. `scada-conf-observe.service` runs after `scada-tagd`
and records how the apply went:

```
systemctl start scada-tagd.service scada-conf-observe.service
systemctl status scada-tagd.service
ls -ln /dev/shm/scada /dev/shm/scada/current/
```

The status shows `active (running)`, the user `scada-tagd` and the status
line `Generation 1`. The directory listing shows:

| Entry | Mode | Owner and group |
| --- | --- | --- |
| `/dev/shm/scada` | `drwxr-s---` (2750) | `scada-tagd`, `scada` |
| `current -> gen-1` | a symbolic link | `scada-tagd`, `scada` |
| `gen-1` | `drwxrws--T` (3770) | `scada-tagd`, `scada` |
| `gen-1/header`, `gen-1/proc.tagd` | `-rw-r-----` (0640) | `scada-tagd`, `scada` |

Then look at the store and the oneshots' journal:

```
ls -ln /var/lib/scada/conf
journalctl -u scada-conf-recover.service -u scada-conf-observe.service
```

The store's root is `drwxr-s---` (2750), owner root, group `scada`, and
`active` is a symbolic link to `versions/1`. The journal of
`scada-conf-recover.service` shows the first commit of version 1.
`scada-tagd` reports the version it built, and it is the one process the
first-start tree's apply waits for, so `scada-conf-observe.service` records
the result `applied` and exits 0; both units stay `active (exited)` for the
rest of the boot. A unit
that fails shows its reason in its journal; `services/scada-conf/README.md`
lists the exit statuses and the `MESSAGE_ID` of each record a query must
find.

Restart `scada-tagd` and see that the generation is reused:

```
systemctl restart scada-tagd.service
journalctl -u scada-tagd.service -n 5
readlink /dev/shm/scada/current
```

The journal shows `generation reused` with `GENERATION=1`, and `current`
still points to `gen-1`. A commit of another tree changes the tag-set file;
the next restart then shows `generation created` with the next number.

The service needs no capability: `systemctl show -p CapabilityBoundingSet
scada-tagd.service` prints an empty value.

Put the site's own tree in place with `scadactl config stage`,
`config validate` and `config commit` (`tools/scadactl/README.md`).

## 8. Look at the tag database with scadactl

`scadactl` reads the tag database directly and only reads
(`tools/scadactl/README.md`). It runs as root, or as a user in the group
`scada`:

```
scadactl status
scadactl tag list
scadactl tag watch 'plant.*'      # Ctrl-C stops it
```

`status` shows generation 1, `scada-tagd up`, and the process `tagd`
RUNNING. A user outside the group gets `no permission to read the tag
database`.

Membership of the group `scada` means unaudited read access to every tag:
`scadactl` records nothing, and neither does the library. It also allows
creating files in the generation directory and locking the `proc` region
of a process, which can keep that process from attaching. That is a power
the group already has for the services; `scadactl` uses neither. Add only
accounts to `scada` that are trusted that far (decision D-42).

## 9. Remove it again

```
systemctl stop scada-hello.service scada-tagd.service \
    scada-conf-observe.service scada-conf-recover.service
rm -rf /dev/shm/scada
tar -tf scada-stage.tar | grep -v '/$' | sed 's|^\./|/|' | xargs rm -f
rm -rf /etc/scada /var/lib/scada /usr/lib/scada /usr/share/scada
systemctl daemon-reload
userdel scada-hello
userdel scada-tagd
userdel scada-check
groupdel scada
```

Remove the `include /usr/share/scada/time-client/scada.conf` line from
the time client's configuration too, and restart the time client, which
otherwise reads a file that no longer exists.

The tar listing is used so that only files that came from the tree are
removed. `rm -rf /var/lib/scada` deletes all runtime data.

## 10. Upgrade or roll back

Every service carries its own copy of `libscada-tag`, and a service of one
build cannot share a generation with `scada-tagd` of a build of another
layout version (tag database contract, migration to 2.0). An upgrade or a
rollback therefore replaces every service together with `scada-tagd`, and
this step is required.

It is a planned outage. With every unit stopped there is no control:
outputs of `scada-io` go to their `on_shutdown` action, remote devices
fall back to their own behaviour on loss of communication, and commands
and alarms stop until the units run again. Check the `on_shutdown` of the
outputs and the devices' own settings before the upgrade (configuration
schemas 7.4).

1. Record the scada units that run now, so that step 4 starts the same
   ones, then stop every scada unit, in one command, before replacing any
   file:

   ```
   systemctl list-units --type=service --no-legend --plain \
       --state=active,activating,deactivating,reloading 'scada-*' \
       | awk '{ print $1 }' > /root/scada-units
   systemctl stop 'scada-*.service'
   systemctl list-units --state=active,activating,deactivating,reloading 'scada-*'
   ```

   The last command must list no unit. With one `systemctl stop` the stop
   jobs are queued together, so every service stops before `scada-tagd`
   (decision D-297) and its last write of retained values follows theirs.
2. Replace the files (sections 1 and 2).
3. `systemctl daemon-reload`.
4. Start the recorded units again, in one command, so that their start
   jobs are queued together and run in the order of their units
   (`scada-conf-recover` first, then `scada-tagd` and
   `scada-conf-observe`, then the services):

   ```
   systemctl start $(cat /root/scada-units)
   rm /root/scada-units
   ```

A reboot after step 3 is the clean alternative to step 4: it starts every
enabled unit.

If step 1 was skipped, a service of the old build keeps running on the old
generation: `scada-tagd` of the new build cannot set it RETIRING (#234).
Until that process is stopped, its outputs are out of reach of the new
generation's commands and of its control-lost rule. `scada-tagd` then logs,
at its first check and for each such process, the CRITICAL record `process
attached to a generation of another layout version` with GENERATION,
LAYOUT_VERSION and PROCESS (decision D-300):

```
journalctl -u scada-tagd.service MESSAGE_ID=e884dc873bdd4145a04eff5acdaebb72
```

The system tag `sys.proc.tagd.foreign_layout_processes` counts these
processes, each generation and process once; a value above 0 means a unit
must be stopped or restarted. `scada-tagd` keeps their old generation in
`/dev/shm/scada` while any of them holds it, instead of removing it after
30 s (decision D-304), and logs the WARNING `retired generation kept` once,
30 s after it was retired, then the NOTICE `kept generation removed` when
the last one has stopped:

```
journalctl -u scada-tagd.service MESSAGE_ID=c904688c80344b119a18f2c4202cee04
journalctl -u scada-tagd.service MESSAGE_ID=23e7b6a172ca49b5877e4acc84ddcf98
```

Restart the unit of every reported process, `scada-<PROCESS>.service`,
`scada-control` included. A restart is a normal stop and start: the outputs
take their `on_shutdown` action, then `at_start` and the grace of
`control_attach_grace` in the new generation, as at any start. On a serial
line the old driver holds the port until it stops, so the outputs on that
line have no writer in the new generation until then.

### After an upgrade: two causes to look for

`scada-conf-observe.service` checks the active tree against the new build
at the first start after an upgrade. Two outcomes are easy to miss:

- **A local output with write limits is refused** (configuration schemas
  0.22, decision D-275). A writable point of an `io` channel (`rw` or `wo`)
  may not have `write_limits`, given or from a `defaults` map, or
  `storage: nvm`: the stop step writes it after `scada-io` has ended, with
  no write budget to respect. A tree written before 0.22 that has one is
  refused with CF-623 when it is looked at. `scada-conf-observe` then exits
  4 and logs `4cb197dc273d4ce4ac1d28088cc2eb1d`
  (`services/scada-conf/README.md`), and `active` stays as it is. To fix
  it, remove the point's `write_limits` and give it `storage: volatile`,
  then stage, validate and commit the tree (`scadactl config stage`,
  `config validate`, `config commit`).
- **The generated tags are not compared when the validator cannot be looked
  at** (decision D-271). After an upgrade that changed the tags the
  validator generates, `scada-conf-observe` validates the active tree again
  and commits the new tags. If it cannot look at the installed validation
  program, it logs the WARNING `the validator cannot be looked at: the
  generated tags are not compared` and commits nothing, and drivers whose
  tags changed stay down. Find the record, fix the cause (the program is
  missing or unreadable), and start `scada-conf-observe.service` again:

  ```
  journalctl -u scada-conf-observe.service -p warning
  ```
