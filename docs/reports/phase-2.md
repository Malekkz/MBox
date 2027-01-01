# Phase 2 report: the Modbus acceptance (#108)

The figures of the Modbus acceptance of phase 2 (reference 18.2, issue P2-11,
#108). This report covers #108 only, and phase 2 is not complete:
`scada-io` with its simulator, GPIO and IIO backends (P2-10, #107) is still
open, and the phase is signed off only when it is done too (below).

#108 was built in slices, each with its decision:

| Slice | Pull request | Decision | What |
| --- | --- | --- | --- |
| 108-d | #533 | D-337 | Invalid configuration rejected with file and line, on the 300-device tree |
| 108-a | #538 | D-338 | 300 simulated devices polled at their configured rates |
| 108-b | #556 | D-339 | A dead device demoted and recovered at its configured times |
| 108-c | #562 | D-340 | Block-read merging |
| 108-e | #568 | D-340, amended | The performance form, its memory and serial-line gates, and the 600 s measurement |

Every figure below is copied from a job's log, with the job id, the run id,
the architecture and the sample size (D-57). The local measurements of each
slice are in its decision, not here.

## Hardware, and what it means

All figures come from shared GitHub-hosted virtual machines, not the target
board, without a real-time kernel, with neighbours on the same host. The
pipeline prints the architecture and the number of processors of each job
(`machine: x86_64, 4 processors`, `machine: aarch64, 4 processors`); it
does not print the processor model. Every job cited ran on these images:

| Runner | Image | Image version | Processors |
| --- | --- | --- | --- |
| `ubuntu-24.04` | `ubuntu-24.04` | 20261129.29.1 | 4 |
| `ubuntu-24.04-arm` | `ubuntu-24.04-arm` | 20261213.212.1 | 4 |

The serial lines of the tree are ptys the simulator opens, not serial
lines: they show that the driver keeps the timing it computes, not line
timing on a wire. That, and every figure here, must be taken again on the
target board (#41).

The 300-device tree (D-337) is the composition of configuration schemas
14: 10 gateway channels of 20 Modbus TCP inverters, 80 Modbus TCP meters
with a channel each, and 2 RTU lines at 19,200 bit/s with 10 sensors each,
300 devices on 92 channels. Its poll periods: meters 100 ms and 1 s,
gateways 1 s and 10 s, lines 2 s and 10 s. The 20 units of `gw01` are dead
(they answer exception 0x0B after 150 ms), unit 20 of `gw02` is silent, and
`gw10` cannot keep its periods because of its pacing, on purpose (CW-606).

## Criterion 1: 300 devices polled at their configured rates (D-338)

Test: `Modbus300Rates.TheLiveDevicesKeepTheirPeriods`
(`scada-drv-modbus-300-integration-test.others`), run as root in the `unit`
share of the `dev` and sanitizer builds. It samples `period.<group>` of
each gated channel once a second for 60 s: 90 channels (all but `gw01` and
`gw10`), 2 groups each, 60 samples per group. Bound: each sample and each
group's window mean within 10 % of the configured period P (configuration
schemas 14). Test 12: no two requests to one gateway unit closer than its
100 ms pacing less 10 ms for the simulator's stamps (D-281), 90 ms. Under
the sanitizers the upper side of both is reported, not gated (D-338).

| Run (pull request, date) | Job | Architecture, build | Highest single sample | Worst window mean, \|mean/P − 1\| | Worst device mean interval, \|mean/P − 1\| | Longest single interval | Test 12, closest two requests (bound 90 ms) | Test time |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 51537176807 (#538, 2026-12-24) | 159278522635 | x86-64, dev | 1.002 P (`m35.fast`) | 1.76667e-05 (`gw02.slow`) | 3.65433e-05 (`gw04/20/normal`) | 1.04259 P (`m76/1/fast`) | 99.7882 ms (`gw07/17`) | 98.05 s |
| 51537176807 (#538, 2026-12-24) | 159278522568 | ARM64, dev | 1.001 P (`m69.fast`) | 1.23333e-05 (`gw04.slow`) | 2.62447e-05 (`gw04/12/slow`) | 1.02768 P (`m04/1/fast`) | 99.8528 ms (`gw06/10`) | 96.46 s |
| 51682458820 (#568, 2026-12-24) | 159767674128 | x86-64, dev | 1.002 P (`m56.fast`) | 2.4e-05 (`gw02.slow`) | 4.50968e-05 (`gw08/20/slow`) | 1.01723 P (`m56/1/fast`) | 99.477 ms (`gw09/20`) | 98.38 s |
| 51682458820 (#568, 2026-12-24) | 159767674233 | ARM64, dev | 1.001 P (`m32.fast`) | 1.2e-05 (`gw05.slow`) | 1.74748e-05 (`gw03/18/normal`) | 1.09861 P (`m74/1/fast`) | 98.8129 ms (`gw09/3`) | 96.52 s |

Reported only, sanitizer builds (x86-64):

| Run | Job | Build | Highest single sample | Worst window mean | Worst device mean interval | Longest single interval | Test 12 | Test time |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 51537176807 | 159278522948 | asan-ubsan | 1.002 P (`m21.fast`) | 0.000111167 (`gw05.slow`) | 0.00012761 (`line2/10/normal`) | 1.01918 P (`m11/1/fast`) | 99.0549 ms (`gw09/19`) | 98.88 s |
| 51537176807 | 159278522848 | tsan | 1.001 P (`m03.fast`) | 0.000132167 (`gw08.slow`) | 0.000229381 (`gw06/12/slow`) | 1.02298 P (`m63/1/fast`) | 99.1902 ms (`gw09/10`) | 97.84 s |
| 51682458820 | 159767674520 | asan-ubsan | 1.002 P (`m16.fast`) | 8.06667e-05 (`gw09.slow`) | 8.96872e-05 (`line2/10/slow`) | 1.02189 P (`m12/1/fast`) | 99.3781 ms (`gw09/6`) | 96.56 s |
| 51682458820 | 159767674575 | tsan | 1.003 P (`m07.fast`) | 0.000122333 (`gw02.slow`) | 0.000106887 (`gw07/20/normal`) | 1.03038 P (`m07/1/fast`) | 98.9655 ms (`gw04/1`) | 100.06 s |

The same run also gates test 35 (the silent unit's 19 live neighbours stay
RUNNING with no reconnect), the dead units' 0x0B answers never retried, and
both gateways with dead units keeping their connections (D-338).

## Criterion 2: a dead device demoted and recovered (D-339)

Test: `Modbus300Demotion` (`scada-drv-modbus-300-integration-test.Modbus300Demotion`),
on the same tree, as root. Unit 5 of `gw04` goes silent and unit 5 of `gw05`
answers late; each is demoted, probed three times and recovers. Bounds from
the configured keys and the driver interface (D-339); every lower bound
gated in every build, the upper bounds reported under the sanitizers.
Sample size: one failure and recovery per unit per run, three probes each.
The step `Rate figures (300 devices)` prints these lines since #562.

| Figure (s) | Bounds (s) | Run 51639491808 (#562), job 159626537326, x86-64 | job 159626537683, ARM64 | Run 51682458820 (#568), job 159767674128, x86-64 | job 159767674233, ARM64 |
| --- | --- | --- | --- | --- | --- |
| `gw04.inv05` verdict (COMM_FAIL) | [0.6, 6.96] | 0.992141 | 1.11653 | 1.27116 | 1.12574 |
| `gw04.inv05` demotion | [1.8, 13.51] | 2.99213 | 3.11599 | 3.27019 | 3.1254 |
| `gw04.inv05 q_ac` STALE after the last good request | [3, ≈3.21] | 3.00009 | 3.00025 | 3.00023 | 3.00006 |
| `gw04.inv05 p_ac` STALE after the last good request | [1.2, ≈1.41] | 1.2007 | 1.20053 | 1.20045 | 1.20055 |
| `gw05.inv05` verdict (COMM_FAIL) | [0.15, 5.91] | 0.542374 | 0.666002 | 0.82124 | 0.675514 |
| `gw05.inv05` demotion | [1.15, 8.4475] | 2.5414 | 2.66505 | 2.8197 | 2.67458 |
| `gw05.inv05 q_ac` STALE after the last good request | [3, ≈3.21] | 3.15031 | 3.15022 | 3.14898 | 3.15014 |
| `gw05.inv05 p_ac` STALE after the last good request | [3, ≈3.21] | 3.15031 | 3.15022 | 3.14897 | 3.15014 |
| `gw04.inv05` recovery after the due probe | [−0.01, 7.92] | 0.100901 | 0.101293 | 0.10093 | 0.101206 |
| `gw05.inv05` recovery after the due probe | [−0.01, 7.92] | 0.101098 | 0.101612 | 0.101937 | 0.102125 |
| Test time | | 30.89 | 33.62 | 35.09 | 33.56 |

The STALE upper bounds are printed per run (for example 3.21003 and
1.41003 s in job 159626537326); "≈" stands for those. The lower bound
−0.01 s of the probes and of the recovery is not an error: it is the 10 ms
the simulator's request stamps may lag the driver's sends (D-281), allowed
because these times are measured from the stamps (D-339). Each probe came after
its due time by 0.0005 to 0.0017 s on both architectures in run
51682458820 (bounds [−0.01, 6.51] s). Under the sanitizers (run
51682458820, x86-64): verdicts 1.58473 and 1.13262 s, demotions 2.58586 and
2.13004 s, recoveries 0.100971 and 0.101837 s (asan-ubsan, job
159767674520); 1.57789, 1.13479, 2.58557, 2.13067, 0.100406 and 0.101499 s
(tsan, job 159767674575). PR 556's own run, 51596451321, passed the test in
30.93 s (x86-64, job 159478055047) and 33.46 s (ARM64, job 159478054935),
before the step printed these lines.

## Criterion 3: block-read merging (D-340)

Tests: `PlanMerging.*` (`scada-driver-unit-test`) on the planner, and
`ModbusMerging.EachPollReadsThePlannersBlocksAndNothingElse`
(`scada-drv-modbus-process-integration-test.ModbusMerging`) on the wire.
The counts are exact, so there is no sample size: two devices of 126
single-register points 2 apart, `max_registers` 125, read 126 requests a
poll with `max_gap` 0 and 2 with `max_gap` 1, a factor of 63. The test
asserts those counts (`requests_per_scan`), that every request is one of
the planner's blocks, that no bridged register is published, and, since
#568, that every point is written each poll with no `invalid` or
`sentinels` sample. The expected counts come from the planner's rule
(`scada/test/block_merging.h`), never from literals.

| Run (pull request) | Job | Architecture, build | Result |
| --- | --- | --- | --- |
| 51639491808 (#562) | 159626537476 | x86-64, dev | Passed, 3.36 s |
| 51639491808 (#562) | 159626537591 | ARM64, dev | Passed, 3.34 s |
| 51639491808 (#562) | 159626537704 | x86-64, asan-ubsan | Passed, 3.57 s |
| 51639491808 (#562) | 159626537781 | x86-64, tsan | Passed, 3.54 s |
| 51682458820 (#568) | 159767674091 | x86-64, dev | Passed, 5.37 s |
| 51682458820 (#568) | 159767674218 | ARM64, dev | Passed, 5.36 s |

## Criterion 4: invalid configuration rejected with file and line (D-337)

Test: `scada-confctl-modbus-300-test` (`Modbus300Validate.*`,
`Modbus300TemplateFault.*`), through `config validate` and `config commit`
with the real `scada-conf --validate-child` and the real `scada-drv-modbus`
as the `modbus` check. It requires the refusal's errors to be exactly the
set of (file, line, code) the injected faults give: a value of the wrong
type (CF-206), an unknown key on a serial line (CF-201), a loopback host
(CF-622) and two units overlapping on one unit id (CF-601), each in another
file; faults in templates reported at each instance's line (CF-402 at the
200 inverters, CF-650 from the driver's own check at the 20 sensors); a
refused commit leaves no version. Exact, so there is no sample size. Not
in the sanitizer builds (D-337, #523).

| Run (pull request) | Job | Architecture, build | Result |
| --- | --- | --- | --- |
| 51496881654 (#533) | 159147469584 | x86-64, dev | Passed, 11.61 s |
| 51496881654 (#533) | 159147469679 | ARM64, dev | Passed, 12.08 s |
| 51682458820 (#568) | 159767674091 | x86-64, dev | Passed, 15.34 s |
| 51682458820 (#568) | 159767674218 | ARM64, dev | Passed, 12.47 s |

## Performance and measurements (D-340, amended by 108-e)

Test: `Modbus300Perf.TheTreeKeepsItsRatesMemoryAndSilences`
(`scada-drv-modbus-300-integration-test.Modbus300Perf`), the 300-device run
on the `perf` build, as root, in the perf jobs' step `Perf gate as root`.
It gates criterion 1 and test 12 as above, and:

- memory: each service's `Pss_Anon` + `Pss_File` and the tag database's
  blocks, at most 1,500,000,000 bytes (reference 15.2, "memory use of all
  services"). Partial: this harness runs 2 services, `scada-drv-modbus` and
  `scada-tagd`;
- serial lines, from below: each request at least 1,822,917 ns after the
  answer before it (driver interface 7.2, 3.5 characters at 19,200 bit/s
  8N1).

One run per architecture, 60 s window; run 51682458820 (#568, head
`d4e3e137`, 2026-12-24/25):

| Figure | x86-64, job 159767674421 | ARM64, job 159767674528 |
| --- | --- | --- |
| Memory gated (bound 1,500,000,000 bytes) | 31,178,752 bytes | 31,463,424 bytes |
| `Pss_Anon` + `Pss_File`, `scada-drv-modbus` | 21,810 kB | 22,132 kB |
| `Pss_Anon` + `Pss_File`, `scada-tagd` | 3,026 kB | 2,982 kB |
| Tag database, blocks held | 5,746,688 bytes | 5,746,688 bytes |
| Tag database, file sizes | 5,168,496 bytes | 5,168,496 bytes |
| PSS, `scada-drv-modbus` / `scada-tagd` | 28,604 / 4,315 kB | 28,683 / 4,107 kB |
| `scada-drv-modbus` RSS and high-water RSS | 32,960 kB | 32,320 kB |
| `scada-drv-modbus` CPU over the window | 5.51667 % of one processor | 2.45 % of one processor |
| Requests the simulator saw | 1077.58 per s | 1077.58 per s |
| Σ `requests_per_scan` over the 300 devices | 600 | 600 |
| Least serial gap after an answer (bound 1,822,917 ns) | 1,905,643 ns | 1,869,650 ns |
| Test time | 90.20 s | 90.12 s |

The 600 s form runs in the workflow `measurements`, job `modbus-300`, on
x86-64 and ARM64, by hand and every Monday at 03:47 UTC. Its first weekly
run, 52294805627 of 2026-12-28 (head `ffe0c6d5`; it started at 12:27 UTC,
GitHub's schedule delay), passed on both, one 600 s window each:

| Figure | x86-64, job 161726907401 | ARM64, job 161726907360 |
| --- | --- | --- |
| Memory gated (bound 1,500,000,000 bytes) | 31,298,560 bytes | 31,601,664 bytes |
| `Pss_Anon` + `Pss_File`, `scada-drv-modbus` | 21,927 kB | 22,270 kB |
| `Pss_Anon` + `Pss_File`, `scada-tagd` | 3,026 kB | 2,979 kB |
| Tag database, blocks held | 5,746,688 bytes | 5,746,688 bytes |
| Tag database, file sizes | 5,168,496 bytes | 5,168,496 bytes |
| PSS, `scada-drv-modbus` / `scada-tagd` | 28,766 / 4,378 kB | 28,948 / 4,104 kB |
| `scada-drv-modbus` RSS and high-water RSS | 33,084 kB | 32,588 kB |
| `scada-drv-modbus` CPU over the window | 5.03 % of one processor | 4.805 % of one processor |
| Requests the simulator saw | 1077.06 per s | 1077.07 per s |
| Σ `requests_per_scan` over the 300 devices | 600 | 600 |
| Least serial gap after an answer (bound 1,822,917 ns) | 1,904,319 ns | 1,878,021 ns |
| Test time | 632.04 s | 632.00 s |

Over 600 s, memory, requests and serial gaps are within 1 % of the 60 s
run's: the memory gated grew by 119,808 bytes on x86-64 and 138,240 bytes
on ARM64. The driver's CPU differs more, on shared hosted runners: 5.52 %
then 5.03 % on x86-64, 2.45 % then 4.805 % on ARM64, each far under one
processor.

## Phase 2 acceptance (reference 18.2): the Modbus criteria

Reference 18.1: a phase is complete when its acceptance tests pass in the
automated pipeline on x86-64 and ARM64. The four criteria below are those
of #108. They pass in run 51682458820 (#568, head `d4e3e137`), the last run
before this report; at this report's merge, the checks of its pull
request's head commit are the proof.

| Criterion of reference 18.2, phase 2 | Automated by | Pipeline, both architectures |
| --- | --- | --- |
| 300 simulated Modbus devices polled at configured rates | `Modbus300Rates.TheLiveDevicesKeepTheirPeriods`; `Modbus300Perf.TheTreeKeepsItsRatesMemoryAndSilences` | Passed (dev; sanitizers report the upper side; perf) |
| Demotion and recovery of a dead device | `Modbus300Demotion` | Passed (dev; sanitizers report the upper side) |
| Block-read merging | `PlanMerging.*`; `ModbusMerging.EachPollReadsThePlannersBlocksAndNothingElse` | Passed (dev, asan-ubsan, tsan) |
| Invalid configuration is rejected with file and line | `scada-confctl-modbus-300-test` | Passed (dev; not in the sanitizer builds, D-337) |

These are the Modbus criteria only. Phase 2 is not complete while #107 is
open (below).

## Phase 2 deliverables and their state

| Deliverable (reference 18.2) | Issue | State |
| --- | --- | --- |
| Configuration schemas, driver interface contracts | #98, #99 | Closed |
| `libscada-conf`, tag set from configuration | #100, #101 | Closed |
| `scada-conf`: validate, stage, commit, rollback, history | #102 | Closed |
| Templates and device instances | #103 | Closed |
| `libscada-driver` | #104, #287 | Closed |
| Modbus TCP and RTU drivers and simulators | #105, #106 | Closed |
| `scada-io` with simulator, GPIO and IIO backends | #107 | Open: slices c2b, 107-d2, e2, f and h remain |
| Phase 2 acceptance (Modbus) and this report | #108 | Open: a person's review and sign-off |

Carried forward, open:

- #107: `scada-io`, which phase 2 needs before it is complete.
- #41: every figure here on the target board, and serial timing on a real
  line.
- The memory of all services (reference 15.2): this harness runs 2 of them.
