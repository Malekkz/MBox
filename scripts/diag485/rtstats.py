# DIAGNOSTIC for #485, reverted before review.
# rtstats.py RTDIR: per side, the channel workers' step and wake lateness (ReferenceReload)
# and the scan thread's wake lateness and scan time (ScanProcess), pooled over the rounds, in µs.
import glob, os, sys
R = sys.argv[1]
def q(v, p):
    if not v: return float('nan')
    v = sorted(v); return v[min(len(v) - 1, int(p * (len(v) - 1) + 0.5))]
def show(name, v):
    us = [x / 1000 for x in v]
    return f"{name}: n={len(us)} median {q(us,.5):.1f} p99 {q(us,.99):.1f} p99.9 {q(us,.999):.1f} max {max(us) if us else float('nan'):.1f} µs"
import collections
for side in ('main', 'branch'):
    step, late, swake, sscan = [], [], [], []
    for f in glob.glob(f"{R}/{side}-*-ref/rtprobe-*.txt"):
        for line in open(f):
            p = line.split()
            if p[0] == 'S':
                step.append(int(p[2]))
                if int(p[3]) >= 0: late.append(int(p[3]))
    for f in glob.glob(f"{R}/{side}-*-scan/scanprobe-*.txt"):
        first = True
        for line in open(f):
            p = line.split()
            if p[0] == 'C':
                if not first: swake.append(int(p[2]))
                sscan.append(int(p[3])); first = False
    pol = collections.Counter(); maps = unmaps = 0; nref = len(glob.glob(f"{R}/{side}-*-ref"))
    for f in glob.glob(f"{R}/{side}-*-scan/scanprobe-*.txt"):
        for line in open(f):
            if line.startswith('P '): pol[{'0': 'SCHED_OTHER', '1': 'SCHED_FIFO', '2': 'SCHED_RR'}.get(line.split()[1], line.split()[1])] += 1
    for f in glob.glob(f"{R}/{side}-*-ref/largecount-*.txt"):
        for line in open(f):
            p = line.split()
            if p[0] == 'M': maps += int(p[1]); unmaps += int(p[2])
    if not step and not swake: continue
    print(f"== {side}")
    print(f"  scan loops ran under: {dict(pol)}")
    print(f"  LargeAllocator calls in the driver over {nref} reference reloads: mmap {maps}, munmap {unmaps}")
    print("  workers " + show('step', step)); print("  workers " + show('wake lateness', late))
    print("  scan    " + show('wake lateness', swake)); print("  scan    " + show('scan time', sscan))
