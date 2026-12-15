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
