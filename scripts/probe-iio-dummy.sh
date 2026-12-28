#!/usr/bin/env bash
# Says whether this machine's kernel could give an IIO process test a
# device from the kernel's IIO dummy driver (#107, box 2): whether it has
# the iio_dummy module and the modules it needs, IIO's configfs support,
# and how the running kernel was configured for them. For the pipeline's
# runners, whose kernels the project does not choose.
#
# Usage: scripts/probe-iio-dummy.sh
#
# Read only: it loads no module, mounts nothing, writes nothing and needs
# no root. Loading iio_dummy or making a device in configfs is a change to
# the kernel, which the owner decides first. Always ends with status 0:
# what it finds is a fact to report, never a failure of the job.
set -uo pipefail

echo "kernel: $(uname -srm)"

# A module by name: present (with its file, dependencies and whether it is
# in the kernel's tree), absent, or unknown without modinfo.
module() {
  local name="$1"
  if ! command -v modinfo > /dev/null 2>&1; then
    echo "${name} module: unknown (no modinfo)"
  elif modinfo "${name}" > /dev/null 2>&1; then
    echo "${name} module: present"
    modinfo "${name}" 2>/dev/null | grep -E '^(filename|depends|intree):' || true
  else
    echo "${name} module: absent"
  fi
}
module iio_dummy
module industrialio
module industrialio-sw-device
module industrialio-configfs

# Built into the kernel instead of a module: modinfo above finds no file
# for those, so the kernel's own record says which.
for name in iio_dummy industrialio industrialio_sw_device \
    industrialio_configfs; do
  if grep -qs "/${name}.ko" "/lib/modules/$(uname -r)/modules.builtin"; then
    echo "${name}: built into the kernel"
  fi
done

# How the running kernel was configured, where it says.
config="/boot/config-$(uname -r)"
if [[ -r "${config}" ]]; then
  grep -E '^(# )?CONFIG_(IIO|IIO_SIMPLE_DUMMY|IIO_DUMMY_EVGEN|IIO_SIMPLE_DUMMY_EVENTS|IIO_SIMPLE_DUMMY_BUFFER|IIO_CONFIGFS|IIO_SW_DEVICE)[= ]' \
    "${config}" || echo "${config}: no IIO line"
else
  echo "kernel configuration: not readable at ${config}"
fi

if grep -qw configfs /proc/filesystems; then
  echo "configfs in /proc/filesystems: yes"
else
  echo "configfs in /proc/filesystems: no"
fi
if [[ -d /sys/kernel/config/iio ]]; then
  echo "configfs mounted with IIO: yes"
elif grep -qs ' configfs ' /proc/mounts; then
  echo "configfs mounted with IIO: configfs mounted, IIO's not loaded"
else
  echo "configfs mounted with IIO: no"
fi

if [[ -d /sys/bus/iio ]]; then
  echo "IIO bus: yes, $(find /sys/bus/iio/devices -mindepth 1 -maxdepth 1 \
    2>/dev/null | wc -l) device(s)"
else
  echo "IIO bus: no"
fi
exit 0
