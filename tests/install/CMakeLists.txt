# Tests of the staged install tree: it is installed into the build directory,
# its layout is checked against reference 4.4, and systemd checks every unit.

set(stage "${CMAKE_CURRENT_BINARY_DIR}/stage")
get_property(units GLOBAL PROPERTY SCADA_SERVICE_UNITS)
get_property(oneshot_units GLOBAL PROPERTY SCADA_ONESHOT_UNITS)

add_test(NAME install-stage
  COMMAND "${CMAKE_COMMAND}"
    -DBUILD_DIR=${CMAKE_BINARY_DIR} -DSTAGE=${stage}
    -P "${CMAKE_CURRENT_SOURCE_DIR}/install_stage.cmake")
set_tests_properties(install-stage PROPERTIES FIXTURES_SETUP staged-tree)

add_test(NAME install-layout
  COMMAND "${CMAKE_COMMAND}"
    -DSTAGE=${stage}
    -DBINDIR=${SCADA_INSTALL_BINDIR}
    -DUNITDIR=${SCADA_INSTALL_SYSTEMD_UNITDIR}
    -DSYSUSERSDIR=${SCADA_INSTALL_SYSUSERSDIR}
    -DTMPFILESDIR=${SCADA_INSTALL_TMPFILESDIR}
    -DLIBEXECDIR=${SCADA_INSTALL_LIBEXECDIR}
    -DPRESETDIR=${SCADA_INSTALL_SYSTEMD_PRESETDIR}
    "-DSERIAL_GROUP=${SCADA_SERIAL_GROUP}"
    "-DUNITS=${units}"
    "-DONESHOT_UNITS=${oneshot_units}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/check_layout.cmake")
set_tests_properties(install-layout PROPERTIES FIXTURES_REQUIRED staged-tree)

# Negative cases: the staged tree with one edit that the layout check must
# reject. Each is "<name>|<file>|DELETE|<regex>" or "<name>|<file>|APPEND|<line>".
set(unitdir "${SCADA_INSTALL_SYSTEMD_UNITDIR}")
set(rejected_cases
  "tagd-not-after-recover|${unitdir}/scada-tagd.service|DELETE|^After=scada-conf-recover\\.service$"
  "tagd-wants-recover|${unitdir}/scada-tagd.service|APPEND|Wants=scada-conf-recover.service"
  "observe-no-timeout|${unitdir}/scada-conf-observe.service|DELETE|^TimeoutStartSec="
  "observe-remain-no|${unitdir}/scada-conf-observe.service|APPEND|RemainAfterExit=no"
  "observe-capability-override|${unitdir}/scada-conf-observe.service|APPEND|CapabilityBoundingSet=~CAP_KILL"
  "observe-private-network|${unitdir}/scada-conf-observe.service|APPEND|PrivateNetwork=yes"
  "observe-second-timeout|${unitdir}/scada-conf-observe.service|APPEND|TimeoutStartSec=1s"
  "recover-restarted|${unitdir}/scada-conf-recover.service|APPEND|Restart=on-failure"
  "recover-syscall-filter|${unitdir}/scada-conf-recover.service|APPEND|SystemCallFilter=@system-service"
  "user-missing|${SCADA_INSTALL_SYSUSERSDIR}/scada-processes.conf|DELETE|scada-audit"
  "preset-without-observe|${SCADA_INSTALL_SYSTEMD_PRESETDIR}/50-scada.preset|DELETE|scada-conf-observe"
  "drivers-default-arenas|${unitdir}/scada-drv-.service.d/environment.conf|DELETE|^Environment=MALLOC_ARENA_MAX=1$"
  "drivers-second-arena-setting|${unitdir}/scada-drv-.service.d/environment.conf|APPEND|Environment=MALLOC_ARENA_MAX=8"
  "drivers-dynamic-mmap-threshold|${unitdir}/scada-drv-.service.d/environment.conf|DELETE|^Environment=MALLOC_MMAP_THRESHOLD_=65536$"
  # The stop timeout covers a write in flight (D-257): a second, shorter one.
  "modbus-stop-timeout-short|${unitdir}/scada-drv-modbus.service.d/stop.conf|APPEND|TimeoutStopSec=15s"
  # The drop-in must reach each driver unit, and one must be installed
  # (D-257, D-263): without the drop-in, and with no driver unit in UNITS.
  "drivers-dropin-removed|${unitdir}/scada-drv-.service.d/environment.conf|REMOVE|1"
  "no-driver-unit|-|DROP_UNIT|scada-drv-modbus.service")
foreach(case IN LISTS rejected_cases)
  string(REPLACE "|" ";" fields "${case}")
  list(GET fields 0 name)
  list(GET fields 1 edited)
  list(GET fields 2 how)
  list(GET fields 3 what)
  add_test(NAME install-layout-rejects-${name}
    COMMAND "${CMAKE_COMMAND}"
      -DSTAGE=${stage}
      -DCOPY=${CMAKE_CURRENT_BINARY_DIR}/rejects/${name}
      -DFILE=${edited}
      "-D${how}=${what}"
      -DBINDIR=${SCADA_INSTALL_BINDIR}
      -DUNITDIR=${SCADA_INSTALL_SYSTEMD_UNITDIR}
      -DSYSUSERSDIR=${SCADA_INSTALL_SYSUSERSDIR}
      -DTMPFILESDIR=${SCADA_INSTALL_TMPFILESDIR}
      -DLIBEXECDIR=${SCADA_INSTALL_LIBEXECDIR}
      -DPRESETDIR=${SCADA_INSTALL_SYSTEMD_PRESETDIR}
      "-DSERIAL_GROUP=${SCADA_SERIAL_GROUP}"
      "-DUNITS=${units}"
      "-DONESHOT_UNITS=${oneshot_units}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/check_layout_rejects.cmake")
  set_tests_properties(install-layout-rejects-${name} PROPERTIES
    FIXTURES_REQUIRED staged-tree
    LABELS integration
    TIMEOUT 300
    ENVIRONMENT "${SCADA_TEST_ENVIRONMENT}")
endforeach()

# The serial device group option (#106; D-288), in script mode on a copy
# of the staged tree: the name check, and the layout check of a tree with
# the drop-in rendered for a test group, with each wrong form rejected.
# CI builds no tree with the option set; this is its test.
add_test(NAME install-serial-group
  COMMAND "${CMAKE_COMMAND}"
    -DSTAGE=${stage}
    -DCOPY=${CMAKE_CURRENT_BINARY_DIR}/serial-group
    -DMODULE=${PROJECT_SOURCE_DIR}/cmake/ScadaSerialGroup.cmake
    -DTEMPLATE=${PROJECT_SOURCE_DIR}/deploy/systemd/scada-drv-.service.d/serial.conf.in
    -DBINDIR=${SCADA_INSTALL_BINDIR}
    -DUNITDIR=${SCADA_INSTALL_SYSTEMD_UNITDIR}
    -DSYSUSERSDIR=${SCADA_INSTALL_SYSUSERSDIR}
    -DTMPFILESDIR=${SCADA_INSTALL_TMPFILESDIR}
    -DLIBEXECDIR=${SCADA_INSTALL_LIBEXECDIR}
    -DPRESETDIR=${SCADA_INSTALL_SYSTEMD_PRESETDIR}
    "-DSERIAL_GROUP=${SCADA_SERIAL_GROUP}"
    "-DUNITS=${units}"
    "-DONESHOT_UNITS=${oneshot_units}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/serial_group_test.cmake")
set_tests_properties(install-serial-group PROPERTIES
  FIXTURES_REQUIRED staged-tree
  LABELS integration
  TIMEOUT 300
  ENVIRONMENT "${SCADA_TEST_ENVIRONMENT}")

# systemd-analyze is needed to run this test. Without it the test fails; it
# is not skipped, because an unchecked unit must not pass for a checked one.
add_test(NAME install-units-verify
  COMMAND "${CMAKE_COMMAND}"
    -DSTAGE=${stage}
    -DUNITDIR=${SCADA_INSTALL_SYSTEMD_UNITDIR}
    "-DUNITS=${units};${oneshot_units}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/verify_units.cmake")
set_tests_properties(install-units-verify PROPERTIES
  FIXTURES_REQUIRED staged-tree)

# The component `test-tools` installs the test tools (the simulator writer
# and the Modbus simulator) on their own.
add_test(NAME install-test-tools
  COMMAND "${CMAKE_COMMAND}"
    -DBUILD_DIR=${CMAKE_BINARY_DIR}
    -DSTAGE=${CMAKE_CURRENT_BINARY_DIR}/test-tools
    -DBINDIR=${SCADA_INSTALL_BINDIR}
    -P "${CMAKE_CURRENT_SOURCE_DIR}/install_test_tools.cmake")

set_tests_properties(install-stage install-layout install-units-verify
  install-test-tools
  PROPERTIES
    LABELS integration
    TIMEOUT 300
    ENVIRONMENT "${SCADA_TEST_ENVIRONMENT}")
