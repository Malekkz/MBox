# scada-io: the local I/O process `io` (driver interface contract 13; #107):
# a thin main over libscada-io and libscada-driver. Installed with its stop
# step, scada-io-safe, and its unit together (#107 107-e2, D-414; D-305's
# install gate): no scada-io runs installed without the stop step.
scada_add_executable(scada-io SOURCES src/main.cpp DEPENDS scada::io)

# The unit's limits (RTPRIO, MEMLOCK, NOFILE; D-297, D-312, D-414) come from
# the table in cmake/ScadaUnitLimits.cmake.
# The unit names the version store (configuration schemas 13.5): scada-io
# runs its `active` version and follows it.
scada_install_service(scada-io
  DESCRIPTION "MBox local I/O"
  WATCHDOG_SEC 10
  ARGUMENTS --store /var/lib/scada/conf)

# The stop and its stop step (D-354, D-359), generated, as the units are,
# so that ExecStopPost names the step where this tree installs it; the
# runtime directory the step reads, and one malloc arena (D-312, D-414).
set(SCADA_IO_SAFE_EXECUTABLE "/${SCADA_INSTALL_LIBEXECDIR}/scada-io-safe")
configure_file(
  "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-io.service.d/stop.conf.in"
  "${CMAKE_CURRENT_BINARY_DIR}/scada-io.service.d/stop.conf" @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/scada-io.service.d/stop.conf"
  DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-io.service.d")
foreach(dropin IN ITEMS runtime environment)
  install(FILES
    "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-io.service.d/${dropin}.conf"
    DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-io.service.d")
endforeach()

# The groups that own the target's GPIO and IIO devices (Q4 of 107-e2), each
# given to scada-io as a supplementary group by its own drop-in, only when
# the build names one (cmake/ScadaSerialGroup.cmake).
include(ScadaSerialGroup)
set(SCADA_GPIO_GROUP "" CACHE STRING
  "Group that owns the target's GPIO character devices, given to scada-io (empty: none)")
set(SCADA_IIO_GROUP "" CACHE STRING
  "Group that owns the target's IIO devices, given to scada-io (empty: none)")
foreach(kind IN ITEMS GPIO IIO)
  string(TOLOWER "${kind}" lower)
  if(NOT SCADA_${kind}_GROUP STREQUAL "")
    scada_device_group_dropin(SCADA_${kind}_GROUP "${SCADA_${kind}_GROUP}"
      "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-io.service.d/${lower}-group.conf.in"
      "${CMAKE_CURRENT_BINARY_DIR}/scada-io.service.d/${lower}-group.conf")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/scada-io.service.d/${lower}-group.conf"
      DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-io.service.d")
  endif()
endforeach()
