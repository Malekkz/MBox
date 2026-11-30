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
  2. makes itself a process group;
  3. sets RLIMIT_CORE 0, FSIZE, NOFILE, CPU and DATA (none when 0, for the
     sanitizer builds), each soft equal to hard;
  4. `setgroups(0)`, `setgid`, `setuid` to the check user (skipped in a test
     build);
  5. `PR_SET_PDEATHSIG` SIGKILL, then exits if `getppid` is not the parent
     that forked it;
  6. `PR_SET_NO_NEW_PRIVS`;
  7. verifies its real, effective and saved uids and gids, no supplementary
     group, no effective, permitted or ambient capability, and that
     `setuid(0)` fails;
  8. `execve` with an empty environment.
  The first step that fails is reported to the parent through a
  close-on-exec pipe (`SetupStep` and errno), and nothing runs. The parent
  reads standard output up to its limit (one byte more kills the child),
  keeps standard error up to its limit and drops the rest, and kills the
  process group with SIGKILL when the child ends, at the wall-clock limit,
  or when the output passes its limit.
- Between fork and exec the child makes async-signal-safe system calls
  only and allocates nothing, so a caller with threads may use it.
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
  and input, or misbehaves on request. Run as root, the child drops to
  nobody (65534); otherwise it runs as the caller. The data-limit checks
  are built only where a data limit can hold: not under a sanitizer, and
  not in a cross build run under qemu-user, which does not apply a guest's
  RLIMIT_DATA (native ARM64 runs them). In the `tsan` build the probe is
  built without ThreadSanitizer, whose runtime writes a file at start-up
  that RLIMIT_FSIZE 0 forbids (D-202).
- `scada-confchild-root-test` (label `root`): the drop to nobody, with
  supplementary groups in the caller; a target of uid or gid 0 and a root
  test build refused by the verification; capabilities kept by secure bits
  refused.
