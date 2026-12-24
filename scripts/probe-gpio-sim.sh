#!/usr/bin/env bash
# Says whether this machine's kernel could give the gpio-sim test a GPIO
# chip (#107 slice 107-g, decision D-345): whether it has the gpio-sim
# module, configfs and the GPIO bus. For the pipeline's runners, whose
# kernels the project does not choose.
#
# Usage: scripts/probe-gpio-sim.sh
#
# Read only: it loads no module, mounts nothing and needs no root. Loading
# gpio-sim or mounting configfs is a change to the kernel, which the
# committee decides first. Always ends with status 0: what it finds is a
# fact to report, never a failure of the job.
set -uo pipefail

echo "kernel: $(uname -srm)"

if ! command -v modinfo > /dev/null 2>&1; then
  module="unknown (no modinfo)"
elif modinfo gpio-sim > /dev/null 2>&1; then
  module="present"
  modinfo gpio-sim 2>/dev/null | grep -E '^(filename|depends|intree):' || true
else
  module="absent"
fi
echo "gpio-sim module: ${module}"

if grep -qw configfs /proc/filesystems; then
  echo "configfs in /proc/filesystems: yes"
else
  echo "configfs in /proc/filesystems: no"
fi
if [[ -d /sys/kernel/config/gpio-sim ]]; then
  echo "configfs mounted with gpio-sim: yes"
elif grep -qs ' configfs ' /proc/mounts; then
  echo "configfs mounted with gpio-sim: configfs mounted, gpio-sim not loaded"
else
  echo "configfs mounted with gpio-sim: no"
fi

if [[ -d /sys/bus/gpio ]]; then
  echo "GPIO bus: yes, $(find /sys/bus/gpio/devices -mindepth 1 -maxdepth 1 \
    2>/dev/null | wc -l) device(s)"
else
  echo "GPIO bus: no"
fi
exit 0
