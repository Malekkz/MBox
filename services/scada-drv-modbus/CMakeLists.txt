# The Modbus driver process `drv-modbus` (decision D-257): a thin main over
# libscada-drv-modbus and libscada-driver.
scada_add_executable(scada-drv-modbus SOURCES src/main.cpp
  DEPENDS scada::drv-modbus)
# The unit's descriptor limit, as every driver's (D-414), comes from the
# table in cmake/ScadaUnitLimits.cmake.
# The unit names the version store (configuration schemas 13.5): the driver
# runs its `active` version and follows it.
scada_install_service(scada-drv-modbus
  DESCRIPTION "MBox Modbus driver"
  WATCHDOG_SEC 10
  ARGUMENTS --store /var/lib/scada/conf)

foreach(dropin IN ITEMS stop memory)
  install(FILES
    "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-drv-modbus.service.d/${dropin}.conf"
    DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-drv-modbus.service.d")
endforeach()

# The link test of D-185: the executable links the expanded file's reader
# of libscada-conf, never its parser, its validator or its expansion.
if(BUILD_TESTING)
  add_test(NAME scada-drv-modbus-link-test
    COMMAND "${CMAKE_COMMAND}" "-DSCADA_NM=${CMAKE_NM}"
      "-DSCADA_FILE=$<TARGET_FILE:scada-drv-modbus>"
      "-DSCADA_FORBIDDEN=${SCADA_DRIVER_FORBIDDEN_SYMBOLS}"
      -P "${PROJECT_SOURCE_DIR}/cmake/ForbidSymbols.cmake")
  set_tests_properties(scada-drv-modbus-link-test
    PROPERTIES LABELS unit TIMEOUT 60)
endif()
