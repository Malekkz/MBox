#!/usr/bin/env bash
# DIAGNOSTIC for #485 (fix b), reverted before review: on the machine it runs on,
# measures the settle gate (D-282) and gate 145 under --repeat, and the workers'
# and the scan thread's lateness across reloads with a probe patched in for the
# run only. Prints everything; fails nothing.
# Usage: scripts/diag485/run.sh <side name> <source tree> <out dir>
set -uo pipefail
side=$1; tree=$(cd "$2" && pwd); out=$(mkdir -p "$3" && cd "$3" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
{ echo "side=$side commit=$(git -C "$tree" rev-parse HEAD)"; uname -a; nproc; echo "page size $(getconf PAGESIZE)"; } | tee "$out/machine.txt"
python3 "$here/probe_workers.py" "$tree" && python3 "$here/probe_scan.py" "$tree" && python3 "$here/probe_count.py" "$tree" &&
python3 "$here/probe_exit.py" "$tree" libs/scada-driver/tests/drv_scan_test_support.cpp libs/scada-drv-modbus/src/run.cpp libs/scada-driver/tests/drv_test_run.cpp || exit 2
(cd "$tree" && cmake --preset perf > "$out/configure.log" 2>&1 && cmake --build --preset perf -j "$(nproc)" > "$out/build.log" 2>&1) || { tail -40 "$out/build.log"; exit 2; }
cd "$tree"
gate141='^scada-driver-compile-memory-perf-test.GenerationChangeMemory.ThirtyChangesOfTheConvertingTreeUnderTheDeployedEnvironmentSettle$'
gate145='^scada-driver-compile-memory-perf-test.GenerationChangeMemory.FiveChangesOfTheStringChannelsTreeWithOneArenaAddNothingAfterTheFirst$'
ctest --preset perf -R "$gate141" --repeat until-fail:10 -V > "$out/gate141.log" 2>&1; echo "gate 141 (until-fail:10): exit $?, passed $(grep -c 'Test #[0-9]*: .*Settle \.* *Passed' "$out/gate141.log") times"
grep -E 'change [0-9]+: VmPeak|after the start' "$out/gate141.log" | head -62
ctest --preset perf -R "$gate145" --repeat until-fail:5 -V > "$out/gate145.log" 2>&1; echo "gate 145 (until-fail:5): exit $?, passed $(grep -c 'Test #[0-9]*: .*AddNothingAfterTheFirst \.* *Passed' "$out/gate145.log") times"
grep -E 'VmPeak' "$out/gate145.log" | head -20
B=$tree/build/perf
for i in 1 2 3; do
  mkdir -p "$out/rt/$side-$i-ref" "$out/rt/$side-$i-scan"
  SCADA_RT_PROBE_DIR="$out/rt/$side-$i-ref" ctest --test-dir build/perf -R '^scada-driver-process-integration-test.ReferenceReload$' > "$out/ref-$i.log" 2>&1; echo "reference reload $i: exit $?"
  SCADA_RT_PROBE_DIR="$out/rt/$side-$i-scan" SCADA_TAGD_COMMAND=$B/services/scada-tagd/scada-tagd SCADA_DRV_SCAN_TEST_COMMAND=$B/libs/scada-driver/tests/scada-drv-scan-test \
    timeout 900 "$B/tests/integration/scada-driver-scan-integration-test" --gtest_filter='ScanProcess.AGenerationChangeRunsTheNextGeneration:ScanProcess.ALiveReloadGoesThroughTheDetachAndReopens' --gtest_repeat=20 > "$out/scan-$i.log" 2>&1
  echo "scan rig $i: exit $?, $(grep -c '\[       OK \]' "$out/scan-$i.log") passed"
done
python3 "$here/rtstats.py" "$out/rt"
exit 0
