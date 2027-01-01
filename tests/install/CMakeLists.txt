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

# scada-io's unit's values, from the one table both the unit and the check
# read (cmake/ScadaUnitLimits.cmake, D-414), and the sysctl switch.
set(io_unit_values
  "-DIO_MEMLOCK=${SCADA_IO_LIMIT_MEMLOCK_BYTES}"
  "-DNOFILE_FLOOR=${SCADA_UNIT_LIMIT_NOFILE}"
  "-DIO_LOG_INTERVAL=${SCADA_IO_LOG_RATE_LIMIT_INTERVAL}"
  "-DIO_LOG_BURST=${SCADA_IO_LOG_RATE_LIMIT_BURST}"
  "-DSYSCTL=${SCADA_INSTALL_SYSCTL}"
  "-DSYSCTLDIR=${SCADA_INSTALL_SYSCTLDIR}"
  "-DGPIO_GROUP=${SCADA_GPIO_GROUP}"
  "-DIIO_GROUP=${SCADA_IIO_GROUP}")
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
    ${io_unit_values}
    -P "${CMAKE_CURRENT_SOURCE_DIR}/check_layout.cmake")
set_tests_properties(install-layout PROPERTIES FIXTURES_REQUIRED staged-tree)

# Negative cases: the staged tree with one edit that the layout check must
# reject. Each is "<name>|<file>|<how>|<what>", <how> one of DELETE, APPEND,
# REMOVE, CREATE, CHMOD or DROP_UNIT (check_layout_rejects.cmake), optionally
# followed by "|APPEND|<line>" after a DELETE, or "|CREATE_ALSO|<path>:<line>"
# for a second file. In CREATE, "<newline>" separates lines.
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
  "no-driver-unit|-|DROP_UNIT|scada-drv-modbus.service"
  # Ordered after scada-tagd and only ordered; no swap (D-297, D-227).
  "modbus-not-after-tagd|${unitdir}/scada-drv-modbus.service|DELETE|^After=|APPEND|After=scada-conf-recover.service"
  "modbus-wants-tagd|${unitdir}/scada-drv-modbus.service|APPEND|Wants=scada-tagd.service"
  "modbus-partof-tagd|${unitdir}/scada-drv-modbus.service|APPEND|PartOf=scada-tagd.service"
  "dropin-binds-tagd|${unitdir}/scada-drv-modbus.service.d/tagd.conf|CREATE|BindsTo=scada-tagd.service"
  "dropin-empty-after|${unitdir}/scada-drv-modbus.service.d/order.conf|CREATE|After="
  "modbus-swap|${unitdir}/scada-drv-modbus.service|DELETE|^MemorySwapMax=0$"
  # One restart limit for every service, in the template only (D-321).
  "tagd-no-start-limit-burst|${unitdir}/scada-tagd.service|DELETE|^StartLimitBurst=5$"
  "modbus-start-limit-off|${unitdir}/scada-drv-modbus.service|DELETE|^StartLimitIntervalSec=600$|APPEND|StartLimitIntervalSec=0"
  "tagd-restart-1s|${unitdir}/scada-tagd.service|DELETE|^RestartSec=5s$|APPEND|RestartSec=1"
  "dropin-start-limit-burst|${unitdir}/scada-tagd.service.d/limit.conf|CREATE|[Unit]<newline>StartLimitBurst=0"
  "modbus-restart-dropin-back|${unitdir}/scada-drv-modbus.service.d/restart.conf|CREATE|[Unit]<newline>StartLimitIntervalSec=600<newline>StartLimitBurst=10<newline>[Service]<newline>RestartSec=5s"
  "dropin-start-limit-old-name|${unitdir}/scada-drv-modbus.service.d/legacy.conf|CREATE|[Unit]<newline>StartLimitInterval=0"
  # journald's rate limit pinned in the driver units only, and no drop-in
  # changes it (D-314).
  "modbus-no-log-rate-burst|${unitdir}/scada-drv-modbus.service|DELETE|^LogRateLimitBurst="
  "modbus-log-rate-interval-10s|${unitdir}/scada-drv-modbus.service|DELETE|^LogRateLimitIntervalSec=|APPEND|LogRateLimitIntervalSec=10s"
  "tagd-log-rate|${unitdir}/scada-tagd.service|APPEND|LogRateLimitBurst=10000"
  "dropin-log-rate-off|${unitdir}/scada-drv-modbus.service.d/journal.conf|CREATE|LogRateLimitIntervalSec=0"
  # The limits table: the unit and unit-limits.json agree (D-297).
  # scada-io, its stop step and its unit (#107 107-e2, D-414; D-305's
  # install gate, D-354, D-359, D-312, D-349): each one missing or wrong.
  "io-program-missing|${SCADA_INSTALL_BINDIR}/scada-io|REMOVE|1"
  "io-safe-missing|${SCADA_INSTALL_LIBEXECDIR}/scada-io-safe|REMOVE|1"
  "io-safe-in-bindir|${SCADA_INSTALL_BINDIR}/scada-io-safe|CREATE|#!/bin/sh"
  "io-other-program|${SCADA_INSTALL_BINDIR}/scada-io-sim|CREATE|#!/bin/sh"
  "io-unit-missing|${unitdir}/scada-io.service|REMOVE|1"
  "io-no-nofile|${unitdir}/scada-io.service|DELETE|^LimitNOFILE="
  "io-nofile-below-floor|${unitdir}/scada-io.service|DELETE|^LimitNOFILE=|APPEND|LimitNOFILE=1024"
  "io-nofile-above-the-program|${unitdir}/scada-io.service|DELETE|^LimitNOFILE=|APPEND|LimitNOFILE=70000"
  "io-no-memlock|${unitdir}/scada-io.service|DELETE|^LimitMEMLOCK="
  "io-no-rtprio|${unitdir}/scada-io.service|DELETE|^LimitRTPRIO="
  "io-restarted-after-limit|${unitdir}/scada-io.service.d/stop.conf|DELETE|^RestartPreventExitStatus="
  "io-no-execstoppost|${unitdir}/scada-io.service.d/stop.conf|DELETE|^ExecStopPost="
  "io-stop-timeout-short|${unitdir}/scada-io.service.d/stop.conf|DELETE|^TimeoutStopSec=|APPEND|TimeoutStopSec=15s"
  "io-killmode-control-group|${unitdir}/scada-io.service.d/stop.conf|DELETE|^KillMode=|APPEND|KillMode=control-group"
  "io-no-runtime-preserve|${unitdir}/scada-io.service.d/runtime.conf|DELETE|^RuntimeDirectoryPreserve="
  "io-runtime-mode-0755|${unitdir}/scada-io.service.d/runtime.conf|DELETE|^RuntimeDirectoryMode=|APPEND|RuntimeDirectoryMode=0755"
  "io-default-arenas|${unitdir}/scada-io.service.d/environment.conf|DELETE|^Environment=MALLOC_ARENA_MAX=1$"
  "io-other-dropin|${unitdir}/scada-io.service.d/override.conf|CREATE|[Service]"
  "io-log-rate-default|${unitdir}/scada-io.service|DELETE|^LogRateLimitBurst=|APPEND|LogRateLimitBurst=10000"
  "io-scheduler-in-unit|${unitdir}/scada-io.service|APPEND|CPUSchedulingPolicy=fifo"
  "io-scheduler-in-dropin|${unitdir}/scada-io.service.d/stop.conf|APPEND|CPUSchedulingPriority=50"
  "io-sysctl-missing|usr/share/scada/sysctl.d/50-scada-io.conf|REMOVE|1"
  # A unit that restricts devices must allow scada-io's back (Q4 of 107-e2;
  # the systems reviewer's conditions on PR 693, D-415).
  "io-private-devices|${unitdir}/scada-io.service.d/stop.conf|APPEND|PrivateDevices=yes"
  "io-private-devices-with-allow|${unitdir}/scada-io.service.d/stop.conf|APPEND|PrivateDevices=yes<newline>DeviceAllow=char-gpiochip rw<newline>DeviceAllow=char-iio rw"
  "io-protect-kernel-tunables|${unitdir}/scada-io.service|APPEND|ProtectKernelTunables=yes"
  "io-private-devices-capital|${unitdir}/scada-io.service|APPEND|PrivateDevices=Yes"
  "io-device-allow-emptied|${unitdir}/scada-io.service|APPEND|DeviceAllow=char-gpiochip rw<newline>DeviceAllow=char-iio rw<newline>DeviceAllow=<newline>DeviceAllow=char-ttyS rw"
  "io-device-policy-closed-last|${unitdir}/scada-io.service|APPEND|DevicePolicy=auto<newline>DevicePolicy=closed"
  "io-device-allow-serial-only|${unitdir}/scada-io.service.d/environment.conf|APPEND|DeviceAllow=char-ttyS rw"
  "io-device-allow-without-iio|${unitdir}/scada-io.service|APPEND|DeviceAllow=char-gpiochip rw"
  "io-device-policy-closed|${unitdir}/scada-io.service|APPEND|DevicePolicy=closed"
  "io-group-without-option|${unitdir}/scada-io.service.d/gpio-group.conf|CREATE|[Service]<newline>SupplementaryGroups=gpio"
  # No installed unit or drop-in names the simulator state (D-309).
  "sim-state-in-unit|${unitdir}/scada-tagd.service|APPEND|Environment=SCADA_IO_SIM_STATE=/tmp/state"
  "sim-state-in-dropin|${unitdir}/scada-tagd.service.d/sim.conf|CREATE|[Service]<newline>Environment=SCADA_IO_SIM_STATE=/tmp/state"
  "sim-state-in-environment-file|${unitdir}/scada-tagd.service|APPEND|EnvironmentFile=-/usr/share/scada/sim.env|CREATE_ALSO|usr/share/scada/sim.env:SCADA_IO_SIM_STATE=/tmp/state"
  "sim-state-in-etc|etc/scada/sim.env|CREATE|SCADA_IO_SIM_STATE=/tmp/state"
  "limits-json-missing|usr/share/scada/unit-limits.json|REMOVE|1"
  "limits-json-unlisted|usr/share/scada/unit-limits.json|DELETE|\"scada-drv-modbus\""
  "limits-unit-memlock|${unitdir}/scada-drv-modbus.service|APPEND|LimitMEMLOCK=65536"
  "limits-unit-nofile|${unitdir}/scada-drv-modbus.service|APPEND|LimitNOFILE=1024"
  # The time client's rtcsync (D-301): missing, commented out in each of
  # the four comment forms, misspelt, with a second directive, the file
  # missing, and the file writable by its group.
  "time-client-no-rtcsync|usr/share/scada/time-client/scada.conf|DELETE|^rtcsync$"
  "time-client-rtcsync-commented|usr/share/scada/time-client/scada.conf|DELETE|^rtcsync$|APPEND|# rtcsync"
  "time-client-rtcsync-bang|usr/share/scada/time-client/scada.conf|DELETE|^rtcsync$|APPEND|! rtcsync"
  "time-client-rtcsync-semicolon|usr/share/scada/time-client/scada.conf|DELETE|^rtcsync$|APPEND|<semicolon> rtcsync"
  "time-client-rtcsync-percent|usr/share/scada/time-client/scada.conf|DELETE|^rtcsync$|APPEND|% rtcsync"
  "time-client-rtcsync-misspelt|usr/share/scada/time-client/scada.conf|DELETE|^rtcsync$|APPEND|rtcsyn"
  "time-client-second-directive|usr/share/scada/time-client/scada.conf|APPEND|server 192.0.2.1 iburst"
  "time-client-missing|usr/share/scada/time-client/scada.conf|REMOVE|1"
  "time-client-mode-0664|usr/share/scada/time-client/scada.conf|CHMOD|0664")
foreach(case IN LISTS rejected_cases)
  string(REPLACE "|" ";" fields "${case}")
  list(GET fields 0 name)
  list(GET fields 1 edited)
  list(GET fields 2 how)
  list(GET fields 3 what)
  set(second "")
  list(LENGTH fields field_count)
  if(field_count EQUAL 6)
    list(GET fields 4 second_how)
    list(GET fields 5 second_what)
    set(second "-D${second_how}=${second_what}")
  endif()
  add_test(NAME install-layout-rejects-${name}
    COMMAND "${CMAKE_COMMAND}"
      -DSTAGE=${stage}
      -DCOPY=${CMAKE_CURRENT_BINARY_DIR}/rejects/${name}
      -DFILE=${edited}
      "-D${how}=${what}"
      ${second}
      -DBINDIR=${SCADA_INSTALL_BINDIR}
      -DUNITDIR=${SCADA_INSTALL_SYSTEMD_UNITDIR}
      -DSYSUSERSDIR=${SCADA_INSTALL_SYSUSERSDIR}
      -DTMPFILESDIR=${SCADA_INSTALL_TMPFILESDIR}
      -DLIBEXECDIR=${SCADA_INSTALL_LIBEXECDIR}
      -DPRESETDIR=${SCADA_INSTALL_SYSTEMD_PRESETDIR}
      "-DSERIAL_GROUP=${SCADA_SERIAL_GROUP}"
      "-DUNITS=${units}"
      "-DONESHOT_UNITS=${oneshot_units}"
      ${io_unit_values}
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
    ${io_unit_values}
    -P "${CMAKE_CURRENT_SOURCE_DIR}/serial_group_test.cmake")
set_tests_properties(install-serial-group PROPERTIES
  FIXTURES_REQUIRED staged-tree
  LABELS integration
  TIMEOUT 300
  ENVIRONMENT "${SCADA_TEST_ENVIRONMENT}")

# scada-io's kernel setting (D-357, D-414): shipped for the integrator by
# default, applied at boot with SCADA_INSTALL_SYSCTL on; each place checked
# with the option each way, on copies of the staged tree.
add_test(NAME install-sysctl-switch
  COMMAND "${CMAKE_COMMAND}"
    -DSTAGE=${stage}
    -DCOPY=${CMAKE_CURRENT_BINARY_DIR}/sysctl-switch
    -DBINDIR=${SCADA_INSTALL_BINDIR}
    -DUNITDIR=${SCADA_INSTALL_SYSTEMD_UNITDIR}
    -DSYSUSERSDIR=${SCADA_INSTALL_SYSUSERSDIR}
    -DTMPFILESDIR=${SCADA_INSTALL_TMPFILESDIR}
    -DLIBEXECDIR=${SCADA_INSTALL_LIBEXECDIR}
    -DPRESETDIR=${SCADA_INSTALL_SYSTEMD_PRESETDIR}
    "-DSERIAL_GROUP=${SCADA_SERIAL_GROUP}"
    "-DUNITS=${units}"
    "-DONESHOT_UNITS=${oneshot_units}"
    ${io_unit_values}
    -P "${CMAKE_CURRENT_SOURCE_DIR}/sysctl_switch_test.cmake")
set_tests_properties(install-sysctl-switch PROPERTIES
  FIXTURES_REQUIRED staged-tree
  LABELS integration
  TIMEOUT 300
  ENVIRONMENT "${SCADA_TEST_ENVIRONMENT}")

# scada-io's device groups (107-e2b's Q4), in script mode on a copy of the
# staged tree, as the serial group's: the drop-ins rendered for test groups
# pass the layout check with the groups given and fail it without, and each
# wrong form is rejected. CI builds no tree with the options set.
add_test(NAME install-io-groups
  COMMAND "${CMAKE_COMMAND}"
    -DSTAGE=${stage}
    -DCOPY=${CMAKE_CURRENT_BINARY_DIR}/io-groups
    -DMODULE=${PROJECT_SOURCE_DIR}/cmake/ScadaSerialGroup.cmake
    -DTEMPLATE_DIR=${PROJECT_SOURCE_DIR}/deploy/systemd/scada-io.service.d
    -DBINDIR=${SCADA_INSTALL_BINDIR}
    -DUNITDIR=${SCADA_INSTALL_SYSTEMD_UNITDIR}
    -DSYSUSERSDIR=${SCADA_INSTALL_SYSUSERSDIR}
    -DTMPFILESDIR=${SCADA_INSTALL_TMPFILESDIR}
    -DLIBEXECDIR=${SCADA_INSTALL_LIBEXECDIR}
    -DPRESETDIR=${SCADA_INSTALL_SYSTEMD_PRESETDIR}
    "-DSERIAL_GROUP=${SCADA_SERIAL_GROUP}"
    "-DUNITS=${units}"
    "-DONESHOT_UNITS=${oneshot_units}"
    ${io_unit_values}
    -P "${CMAKE_CURRENT_SOURCE_DIR}/io_groups_test.cmake")
set_tests_properties(install-io-groups PROPERTIES
  FIXTURES_REQUIRED staged-tree
  LABELS integration
  TIMEOUT 300
  ENVIRONMENT "${SCADA_TEST_ENVIRONMENT}")

# The limits table (#311, D-297) with a test-only entry: the entries it
# takes, the unit rendered with limits, and the layout check of a tree with
# it. Phase 2 installs no service with an entry; this is its test.
add_test(NAME install-unit-limits
  COMMAND "${CMAKE_COMMAND}"
    -DSTAGE=${stage}
    -DCOPY=${CMAKE_CURRENT_BINARY_DIR}/unit-limits
    -DMODULE_DIR=${PROJECT_SOURCE_DIR}/cmake
    -DBINDIR=${SCADA_INSTALL_BINDIR}
    -DUNITDIR=${SCADA_INSTALL_SYSTEMD_UNITDIR}
    -DSYSUSERSDIR=${SCADA_INSTALL_SYSUSERSDIR}
    -DTMPFILESDIR=${SCADA_INSTALL_TMPFILESDIR}
    -DLIBEXECDIR=${SCADA_INSTALL_LIBEXECDIR}
    -DPRESETDIR=${SCADA_INSTALL_SYSTEMD_PRESETDIR}
    "-DSERIAL_GROUP=${SCADA_SERIAL_GROUP}"
    "-DUNITS=${units}"
    "-DONESHOT_UNITS=${oneshot_units}"
    ${io_unit_values}
    -P "${CMAKE_CURRENT_SOURCE_DIR}/unit_limits_test.cmake")
set_tests_properties(install-unit-limits PROPERTIES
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
# the Modbus simulator and scada-io-sim) on their own.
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
