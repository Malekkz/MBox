# libscada-confchild

Runs untrusted work of `scada-conf` in a child process that cannot reach the
version store or the tag database (configuration schemas 13.1, ruling C-3 as
amended): a protocol's check mode at stage 7, and the validation of a staged
tree. The child runs as the unprivileged system user `scada-check`, under
fixed resource limits, in a process group of its own, with an empty
environment and only the descriptors given. A crash or a blow-up of memory
in the child takes down the child, not the caller. It links
`libscada-common` only; the name is recorded in D-202.

## What it does

- `check_user.h`:
  - `look_up_check_user`, before the fork, finds `scada-check` and refuses
    it (FAILED_PRECONDITION, with the reason) if it does not exist, has uid
    or gid 0, or has the gid of `scada`. The caller reports CF-1012 and runs
    no child.
  - `drop_for` chooses the test build from the caller's credentials alone:
    real and effective uid both other than 0 and an empty permitted set.
    Any other caller drops, and fails closed if it cannot.
- `child.h`: `run_child` forks, and the child does, in this order (13.1):
  1. places /dev/null, the output pipes and the input (descriptor 3) and
     closes every other descriptor (`close_range`);
  2. makes itself a process group, empties its signal mask, sets every
     signal's disposition to default, and changes to `/`;
  3. sets RLIMIT_CORE 0, NPROC 1, FSIZE, NOFILE, CPU and DATA, each soft
     equal to hard but CPU, whose hard limit is one second past its soft
     one (D-418) (no data limit is accepted in a sanitizer build only, a
     build setting; every other build refuses it);
  4. `setgroups(0)`, `setgid`, `setuid` to the check user (skipped in a test
     build);
  5. `PR_SET_PDEATHSIG` SIGKILL, then exits if `getppid` is not the parent
     that forked it;
  6. `PR_SET_NO_NEW_PRIVS`;
  7. verifies its real, effective and saved uids and gids, no supplementary
     group, no effective or permitted capability, no ambient capability, and
     that `setuid(0)` fails, each a check of its own;
  8. `execve` with an empty environment, or, given
     `ChildSpec::executable_fd`, `execveat` of that descriptor (held as
     descriptor 5, close-on-exec), so that the file the caller opened is the
     one that runs (#259).
  The first step that fails is reported to the parent through a
  close-on-exec pipe (`SetupStep` and errno), and nothing runs. The parent
  waits for that report against the wall-clock limit, so a child stuck
  before exec (a hung path) is killed too. It reads standard output up to
  its limit (one byte more kills the child), keeps standard error up to
  its limit with every byte that is not printable ASCII written `\xHH`
  (no control character or terminal escape reaches a log), and kills the
  process group with SIGKILL when the child ends, at the wall-clock limit,
  or when the output passes its limit. It returns the child's CPU time
  and an upper bound of its peak resident set (`wait4`; it counts from the
  fork, so it can hold the parent's before the exec).
- RLIMIT_NPROC 1: the child starts no process, so nothing it starts can
  call `setsid`, leave the group and run on with fresh budgets. RLIMIT_NPROC
  counts the processes of a user on the host, so `run_child` runs one child
  at a time on the host: on every kernel a second child of the user at once
  fails, its `setuid` succeeding and its `execve` then failing with EAGAIN
  (Linux 6.18). A second call in the process waits for the first (a
  mutex), and then every caller takes an exclusive `flock` on
  `spec.host_lock` (`HOST_LOCK_FILE`, `/run/scada/check.lock`, as root;
  `test_build_lock_file()` in a test build) before the fork and holds it
  until the child is reaped. A caller may take it itself with
  `take_host_lock` and hold it around work of its own (`spec.held_lock`).
  The validation child of 102c-5 holds the same lock, as every child of
  `scada-check` must. The
  file is made 0600; one that is not a regular file of the caller with no
  group or other permission is refused, so that no other user can hold it.
  The wait for it is bounded by `spec.lock_wait` (60 s by default); past
  it the child is `NOT_STARTED` at `SetupStep::HOST_LOCK` (D-203).
- `spec.output_sink`, if set, is handed the child's standard output as it is
  read, in chunks of at most 16 KiB, instead of keeping it. This is how the
  validation child's parts reach their files without root holding them.
  `output_limit` still bounds the total, and a `false` from the sink ends
  the child (`OUTPUT_REFUSED`, "its output was refused").
- `spec.oom_score_adj` (0 to 1000) is written to the child's
  `/proc/self/oom_score_adj` after its limits (`SetupStep::OOM_SCORE`).
  The validation child gets 1000, so that the kernel kills it first on a
  small unit.
- `describe(outcome, limits)` puts how a child ended in the words of
  CF-1012 (slice 102c-4):

  | How it ended | Words |
  | --- | --- |
  | SIGXCPU: the soft CPU limit, N s, whatever CPU time `wait4` reports (the kernel counts the limit on tick samples; `wait4` can be a third short of it on a loaded machine; D-418) | it exceeded its CPU limit of N s |
  | SIGXFSZ | it tried to write a file |
  | The wall-clock limit, before or after exec | it ran past its wall-clock limit of N s |
  | More output than its limit | it wrote more than N bytes to its standard output |
  | The host lock held by another past the wait | it could not start: another check is running |
  | A set-up step failed | it could not start: <step> (<errno text>) |
  | Out of memory | as the program ends: a signal (SIGABRT from an uncaught `std::bad_alloc`, SIGSEGV) or an exit status |
  | A SIGKILL the parent did not send: the hard CPU limit, N + 1 s, for a child that caught, ignored or blocked SIGXCPU; the out-of-memory killer; another process | it ended by signal 9 |
  | Another signal | it ended by signal N |
  | An exit | it exited with status N |

  Any end other than exit 0 or 1 of the program it ran, exit 2 and the
  library's own 127 included, is CF-1012, "the check could not run", never
  a refusal of the tree.
- Between fork and exec the child makes async-signal-safe system calls
  only and allocates nothing, so a caller with threads may use it.
- **For callers:** the parent-death signal is tied by the kernel to the
  thread that forks, not to the process. `run_child` waits for the child
  in that thread, so it holds while `run_child` runs; call it from a thread
  that lives at least that long. `close_range` needs Linux 5.9 (the
  reference's minimum is 5.16).
- Not here: what the child runs and what its output means. Stage 7's check
  run and its output parser come with slice 102c-4, the validation child
  with 102c-5.

## How to run it

It is a library; `scada-conf` (102c-4, 102c-5) is its caller. The user comes
from `deploy/sysusers.d/scada-check.conf`.

## How to test it

```
ctest --preset dev -R scada-confchild          # as the caller, a test build
sudo ctest --preset root -R scada-confchild    # the drop to a real user
```

- `scada-confchild-unit-test`: the lookup's refusals with a fake database,
  and the choice of a test build.
- `scada-confchild-test`: real children of `scada-confchild-probe`, which
  reports its uids, gids, groups, capabilities, limits, descriptors,
  environment, parent-death signal, no-new-privileges flag, process group
  and input, or misbehaves on request. Two threads, and two processes (the
  test and a fork) on one lock file, run their children one after the
  other; a lock held elsewhere is waited for and then refused; a lock file
  others may open, or a link, is refused. The tests share one lock file
  per user in the temporary directory, with libscada-conf's tests of
  stage 7. Run as root, the child drops to
  nobody (65534); otherwise it runs as the caller. The data-limit checks
  are built only where a data limit can hold: not under a sanitizer, and
  not in a cross build run under qemu-user, which does not apply a guest's
  RLIMIT_DATA (native ARM64 runs them). In the sanitizer builds the probe
  is built without sanitizers: ThreadSanitizer's runtime writes a file at
  start-up, which RLIMIT_FSIZE 0 forbids, and LeakSanitizer's starts a
  process at exit, which RLIMIT_NPROC 1 forbids (D-202).
  `scada-confchild-probe-no-sanitizer-test` fails if it ever links one
  (D-343).
- `scada-confchild-root-test` (label `root`): the drop to nobody, with
  supplementary groups in the caller; a target of uid or gid 0 and a root
  test build refused by the verification; capabilities kept by secure bits
  refused.
