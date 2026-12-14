#!/usr/bin/env bash
# Measures the malloc arenas of a driver at a generation change (issue #329,
# decision D-263) and prints the figures as `key=value` lines:
#
# For each arena setting (the C library's default, and MALLOC_ARENA_MAX=1)
# and each of <runs> runs of GenerationChangeMemory.TheStringChannelsTreeTo
# ItselfAddsNoMemory (5 channels): the driver's VmPeak after its start and
# after the change, its VmHWM after the change and after a damaged version
# and its fix (whose rise the gate FIXED_HWM_MARGIN_KIB bounds), the test's
# verdict, and the most malloc arenas and threads the driver had. An arena
# is a 64 MiB reservation of the C library: a read-write mapping and a
# no-access one, together 65,536 KiB, at a 64 MiB boundary.
#
# It only measures: a figure past a gate, or a failed test, is printed, never
# an error. The exit status is not 0 only for a wrong use or a missing build.
#
# Usage: scripts/measure-arenas.sh <build directory> <runs>
#
# The build directory is one configured with the `perf` preset, with the
# targets scada-driver-compile-memory-perf-test, scada-tagd, scada-drv-test
# and scada-drv-test-counted built. Needs python3.
set -uo pipefail

if [[ $# -ne 2 ]] || ! [[ "$2" =~ ^[0-9]+$ ]] || (( $2 < 1 )); then
  echo "usage: $0 <build directory> <runs>" >&2
  exit 2
fi
build=$(cd "$1" && pwd) || exit 2
runs=$2
test_name='GenerationChangeMemory.TheStringChannelsTreeToItselfAddsNoMemory'

# The test program and the environment CTest would give it.
ctest --test-dir "${build}" --show-only=json-v1 \
    -R "^scada-driver-compile-memory-perf-test\\.${test_name//./\\.}\$" \
    > "${build}/arena-tests.json" ||
  exit 2
mapfile -t setup < <(python3 -I - "${build}/arena-tests.json" <<'EOF'
import json, sys
test = json.load(open(sys.argv[1]))["tests"][0]
properties = {p["name"]: p["value"] for p in test["properties"]}
print(properties.get("WORKING_DIRECTORY", "."))
print(test["command"][0])
for entry in properties["ENVIRONMENT"]:
    if entry:
        print(entry)
EOF
)
if (( ${#setup[@]} < 2 )); then
  echo "measure-arenas: the perf test is not in ${build}" >&2
  exit 2
fi
directory=${setup[0]}
program=${setup[1]}
driver=""
for entry in "${setup[@]:2}"; do
  [[ "${entry}" == SCADA_DRV_TEST_COUNTED_COMMAND=* ]] &&
    driver=${entry#SCADA_DRV_TEST_COUNTED_COMMAND=}
done
if [[ -z "${driver}" ]]; then
  echo "measure-arenas: no SCADA_DRV_TEST_COUNTED_COMMAND in the test" >&2
  exit 2
fi

# Samples every process running `driver` until `stop` exists, then prints
# the most arenas and threads one of them had.
sample() {
  python3 -I - "${driver}" "$1" <<'EOF'
import os, sys, time
driver, stop = sys.argv[1], sys.argv[2]
ARENA = 64 << 20
most_arenas = most_threads = 0
def arenas(pid):
    spans = []
    with open(f"/proc/{pid}/maps") as maps:
        for line in maps:
            fields = line.split()
            if len(fields) > 5:  # a file, the heap or the stack
                continue
            first, last = (int(x, 16) for x in fields[0].split("-"))
            spans.append((first, last))
    # An arena: its 64 MiB window at a 64 MiB boundary all anonymous.
    count = 0
    for first, _ in spans:
        if first % ARENA:
            continue
        covered, at = 0, first
        for start, end in spans:
            if start == at and end <= first + ARENA:
                covered += end - start
                at = end
        count += covered == ARENA
    return count
while not os.path.exists(stop):
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            if os.readlink(f"/proc/{pid}/exe") != driver:
                continue
            most_arenas = max(most_arenas, arenas(pid))
            most_threads = max(most_threads, len(os.listdir(f"/proc/{pid}/task")))
        except OSError:
            pass
    time.sleep(0.05)
print(f"arenas={most_arenas} threads={most_threads}")
EOF
}

echo "machine=$(uname -m) processors=$(nproc) page_size=$(getconf PAGESIZE)" \
     "libc=\"$(ldd --version 2>&1 | head -n 1)\""
for setting in default 1; do
  arena_env=()
  [[ "${setting}" != default ]] && arena_env=("MALLOC_ARENA_MAX=${setting}")
  for run in $(seq "${runs}"); do
    stop="${build}/arena-sample.stop"
    rm -f "${stop}"
    sample "${stop}" > "${build}/arena-sample.txt" &
    sampler=$!
    (cd "${directory}" &&
     env "${setup[@]:2}" "${arena_env[@]}" GTEST_FILTER="${test_name}" \
         "${program}") > "${build}/arena-run.txt" 2>&1
    touch "${stop}"
    wait "${sampler}"
    figures=$(python3 -I - "${build}/arena-run.txt" <<'EOF'
import re, sys
text = open(sys.argv[1], errors="replace").read()
keys = {"start_peak_kib": r"VmPeak after the start (\d+)",
        "change_peak_kib": r"after the change (\d+)",
        "change_hwm_kib": r"VmHWM (\d+) KiB, VmHWM after",
        "fixed_hwm_kib": r"VmHWM after a damaged version and its fix (\d+)"}
values = {k: (m.group(1) if (m := re.search(p, text)) else "none")
          for k, p in keys.items()}
if "none" not in (values["change_hwm_kib"], values["fixed_hwm_kib"]):
    values["fixed_rise_kib"] = str(int(values["fixed_hwm_kib"]) -
                                   int(values["change_hwm_kib"]))
values["verdict"] = ("passed" if "[       OK ]" in text else "failed")
print(" ".join(f"{k}={v}" for k, v in values.items()))
EOF
)
    echo "arena_max=${setting} run=${run} ${figures} $(cat "${build}/arena-sample.txt")"
  done
done
rm -f "${build}/arena-sample.stop" "${build}/arena-sample.txt" \
      "${build}/arena-run.txt" "${build}/arena-tests.json"
exit 0
