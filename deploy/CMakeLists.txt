# Parts of the staged tree that belong to no single component.

install(FILES sysusers.d/scada.conf sysusers.d/scada-check.conf
  sysusers.d/scada-processes.conf
  DESTINATION "${SCADA_INSTALL_SYSUSERSDIR}")
# One malloc arena for every driver (D-263, #329): a drop-in that systemd
# applies to each unit named scada-drv-<protocol>.service.
install(FILES systemd/scada-drv-.service.d/environment.conf
  DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-drv-.service.d")
# The serial device group of the driver units (#106; D-288), only when
# the build names one: the default tree has no such drop-in.
include(ScadaSerialGroup)
set(SCADA_SERIAL_GROUP "" CACHE STRING
  "Group that owns the target's serial devices, given to every driver unit (empty: none)")
if(NOT SCADA_SERIAL_GROUP STREQUAL "")
  scada_serial_group_dropin("${SCADA_SERIAL_GROUP}"
    "${CMAKE_CURRENT_SOURCE_DIR}/systemd/scada-drv-.service.d/serial.conf.in"
    "${CMAKE_CURRENT_BINARY_DIR}/serial.conf")
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/serial.conf"
    DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-drv-.service.d")
endif()
# The time client's rtcsync, for its configuration to include (D-301,
# tag database contract 3.4).
install(FILES time-client/scada.conf
  DESTINATION "${SCADA_INSTALL_TIMECLIENTDIR}"
  PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
# /run/scada, made at every boot (configuration schemas 13.2), for the
# host lock of the configuration checks (13.1) among others.
install(FILES tmpfiles.d/scada.conf DESTINATION "${SCADA_INSTALL_TMPFILESDIR}")

# The kernel setting of D-357 for scada-io's locked pages (#107 107-e2,
# D-414). It applies to the whole device at boot, so the product owner
# decides whether the tree installs it (107-e2's Q6): with
# SCADA_INSTALL_SYSCTL on, into systemd's sysctl.d, where it is applied at
# every boot; off, beside the other files for the integrator under
# /usr/share/scada/sysctl.d/, where nothing applies it. Either way scada-io
# warns at its start when the setting is not in force (D-357).
option(SCADA_INSTALL_SYSCTL
  "Install scada-io's kernel setting (D-357) where systemd applies it at boot"
  OFF)
set(SCADA_INSTALL_SYSCTLDIR "usr/lib/sysctl.d" CACHE STRING
  "Directory for sysctl.d files, relative to the root of the staged tree")
if(SCADA_INSTALL_SYSCTL)
  set(sysctl_destination "${SCADA_INSTALL_SYSCTLDIR}")
else()
  set(sysctl_destination "usr/share/scada/sysctl.d")
endif()
install(FILES sysctl.d/50-scada-io.conf DESTINATION "${sysctl_destination}")

# The directories of reference 4.4 that are on disk. They are installed empty
# and owned by root; each is handed to its service's user by the issue that
# adds the service. /run/scada and /dev/shm/scada are on memory-backed
# filesystems and do not exist in the tree: /dev/shm/scada is created at boot
# from tmpfiles.d/scada-tagd.conf, installed with scada-tagd; /run/scada
# from tmpfiles.d/scada.conf, below.
install(DIRECTORY DESTINATION "${SCADA_INSTALL_CONFDIR}")
install(DIRECTORY DESTINATION "${SCADA_INSTALL_LIBEXECDIR}")
install(DIRECTORY DESTINATION "${SCADA_INSTALL_WEBDIR}")
foreach(subdir IN LISTS SCADA_INSTALL_STATE_SUBDIRS)
  install(DIRECTORY DESTINATION "${SCADA_INSTALL_STATEDIR}/${subdir}")
endforeach()
