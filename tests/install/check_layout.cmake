# Checks the staged tree at STAGE against the directory layout of reference
# 4.4. BINDIR, UNITDIR, SYSUSERSDIR and TMPFILESDIR are relative to STAGE;
# UNITS is the list of service units, ONESHOT_UNITS that of the boot
# oneshots.

set(failures 0)

function(expect_directory path)
  if(NOT IS_DIRECTORY "${STAGE}/${path}")
    message(SEND_ERROR "missing directory: ${path}")
  endif()
endfunction()

function(expect_file path)
  if(NOT EXISTS "${STAGE}/${path}" OR IS_DIRECTORY "${STAGE}/${path}")
    message(SEND_ERROR "missing file: ${path}")
  endif()
endfunction()

# Reference 4.4. /run/scada and /dev/shm/scada exist only at runtime.
expect_directory("etc/scada")
expect_directory("var/lib/scada/config-history")
expect_directory("var/lib/scada/hist")
expect_directory("var/lib/scada/journal")
expect_directory("var/lib/scada/retain")
expect_directory("usr/lib/scada")
expect_directory("usr/bin")
expect_file("usr/bin/scadactl")
expect_directory("usr/share/scada/web")

# Licence report and bill of materials (reference 13.6, 16.3).
expect_file("usr/share/doc/scada/licence-report.md")
expect_file("usr/share/doc/scada/sbom.cdx.json")

expect_file("${SYSUSERSDIR}/scada.conf")
# The user of the children of scada-conf (configuration schemas 13.1).
expect_file("${SYSUSERSDIR}/scada-check.conf")
if(NOT UNITS)
  message(SEND_ERROR "no service units are installed")
endif()
foreach(unit IN LISTS UNITS)
  string(REGEX REPLACE "\\.service$" "" service "${unit}")
  expect_file("${BINDIR}/${service}")
  expect_file("${UNITDIR}/${unit}")
  expect_file("${SYSUSERSDIR}/${service}.conf")
endforeach()

# Test tools are not part of the product image (decision D-41).
foreach(tool IN ITEMS scada-sim)
  if(EXISTS "${STAGE}/${BINDIR}/${tool}")
    message(SEND_ERROR "test tool in the staged tree: ${BINDIR}/${tool}")
  endif()
endforeach()

# The base directory of the tag database is created at boot with the owner
# and mode of the tag database contract, section 3.1.
expect_file("${TMPFILESDIR}/scada-tagd.conf")
if(EXISTS "${STAGE}/${TMPFILESDIR}/scada-tagd.conf")
  file(STRINGS "${STAGE}/${TMPFILESDIR}/scada-tagd.conf" tmpfiles_lines
    REGEX "^[^#]")
  set(expected_tmpfiles
    "d /dev/shm/scada 2750 scada-tagd scada -"
    "d /var/lib/scada/retain 2750 scada-tagd scada -")
  if(NOT tmpfiles_lines STREQUAL expected_tmpfiles)
    message(SEND_ERROR
      "scada-tagd.conf does not create /dev/shm/scada and /var/lib/scada/retain as the contract requires: ${tmpfiles_lines}")
  endif()
endif()

# /run/scada and the root of the version store are made at boot as
# configuration schemas 13.2 says.
expect_file("${TMPFILESDIR}/scada.conf")
if(EXISTS "${STAGE}/${TMPFILESDIR}/scada.conf")
  file(STRINGS "${STAGE}/${TMPFILESDIR}/scada.conf" run_lines REGEX "^[^#]")
  set(expected_run_lines
    "d /run/scada 0755 root root -"
    "d /var/lib/scada/conf 2750 root scada -")
  if(NOT run_lines STREQUAL expected_run_lines)
    message(SEND_ERROR
      "scada.conf does not create /run/scada and /var/lib/scada/conf: ${run_lines}")
  endif()
endif()

# The boot oneshots of scada-conf (configuration schemas 13; D-219) and the
# tree --recover commits at the first start (13.5).
expect_file("usr/lib/scada/scada-conf")
expect_file("usr/share/scada/initial-tree/system.yaml")
if(NOT ONESHOT_UNITS STREQUAL
   "scada-conf-recover.service;scada-conf-observe.service")
  message(SEND_ERROR "unexpected oneshot units: ${ONESHOT_UNITS}")
endif()
set(oneshot_lines
  "Type=oneshot" "RemainAfterExit=yes" "NoNewPrivileges=yes"
  "CapabilityBoundingSet=CAP_SETUID CAP_SETGID CAP_CHOWN CAP_FOWNER CAP_FSETID CAP_DAC_OVERRIDE CAP_KILL"
  "AmbientCapabilities=" "ProtectSystem=strict"
  "ReadWritePaths=/var/lib/scada/conf /run/scada"
  "After=systemd-sysusers.service systemd-tmpfiles-setup.service")
set(recover_lines ${oneshot_lines}
  "ExecStart=/usr/lib/scada/scada-conf --recover")
set(observe_lines ${oneshot_lines}
  "ExecStart=/usr/lib/scada/scada-conf --observe"
  "Restart=on-failure" "RestartSec=5s" "RestartPreventExitStatus=2 3 4 5"
  "Wants=scada-tagd.service" "After=scada-tagd.service"
  "After=scada-conf-recover.service")
foreach(oneshot IN ITEMS recover observe)
  set(unit "scada-conf-${oneshot}.service")
  expect_file("${UNITDIR}/${unit}")
  if(NOT EXISTS "${STAGE}/${UNITDIR}/${unit}")
    continue()
  endif()
  file(STRINGS "${STAGE}/${UNITDIR}/${unit}" unit_lines REGEX "^[^#]")
  foreach(line IN LISTS ${oneshot}_lines)
    list(FIND unit_lines "${line}" position)
    if(position EQUAL -1)
      message(SEND_ERROR "${unit} lacks the line: ${line}")
    endif()
  endforeach()
  foreach(line IN LISTS unit_lines)
    # One mount and PID namespace with every process that checks (13.1,
    # D-203); a user other than root could not drop to scada-check; and
    # --recover is not restarted (13).
    if(line MATCHES "^(PrivatePIDs|PrivateMounts|PrivateUsers|DynamicUser|User|Group|RuntimeDirectory|TemporaryFileSystem|BindPaths|Requires)="
       OR (oneshot STREQUAL "recover" AND line MATCHES "^Restart"))
      message(SEND_ERROR "${unit} must not set: ${line}")
    endif()
  endforeach()
endforeach()

# Every service waits for the recovery of the store (13).
foreach(unit IN LISTS UNITS)
  if(EXISTS "${STAGE}/${UNITDIR}/${unit}")
    file(STRINGS "${STAGE}/${UNITDIR}/${unit}" unit_lines REGEX "^[^#]")
    foreach(line IN ITEMS "Wants=scada-conf-recover.service"
                          "After=scada-conf-recover.service")
      list(FIND unit_lines "${line}" position)
      if(position EQUAL -1)
        message(SEND_ERROR "${unit} lacks the line: ${line}")
      endif()
    endforeach()
  endif()
endforeach()

# scada-tagd may write the retain directory (contract, section 12).
expect_file("${UNITDIR}/scada-tagd.service.d/retain.conf")
if(EXISTS "${STAGE}/${UNITDIR}/scada-tagd.service.d/retain.conf")
  file(STRINGS "${STAGE}/${UNITDIR}/scada-tagd.service.d/retain.conf"
    retain_lines REGEX "^ReadWritePaths=")
  if(NOT retain_lines STREQUAL "ReadWritePaths=/var/lib/scada/retain")
    message(SEND_ERROR "the drop-in of scada-tagd does not allow writing /var/lib/scada/retain")
  endif()
endif()

# The stop of scada-tagd is bounded and systemd waits for it (decision D-59).
expect_file("${UNITDIR}/scada-tagd.service.d/stop.conf")
if(EXISTS "${STAGE}/${UNITDIR}/scada-tagd.service.d/stop.conf")
  file(STRINGS "${STAGE}/${UNITDIR}/scada-tagd.service.d/stop.conf"
    stop_lines REGEX "^(TimeoutStopSec|KillMode)=")
  if(NOT stop_lines STREQUAL "TimeoutStopSec=15s;KillMode=mixed")
    message(SEND_ERROR "the stop drop-in of scada-tagd is not TimeoutStopSec=15s and KillMode=mixed: ${stop_lines}")
  endif()
endif()

# The start of scada-tagd may wait for the clock, and systemd waits for it
# (decision D-171).
expect_file("${UNITDIR}/scada-tagd.service.d/start.conf")
if(EXISTS "${STAGE}/${UNITDIR}/scada-tagd.service.d/start.conf")
  file(STRINGS "${STAGE}/${UNITDIR}/scada-tagd.service.d/start.conf"
    start_lines REGEX "^TimeoutStartSec=")
  if(NOT start_lines STREQUAL "TimeoutStartSec=90s")
    message(SEND_ERROR "the start drop-in of scada-tagd is not TimeoutStartSec=90s: ${start_lines}")
  endif()
endif()

# scada-tagd needs no capability beyond its own user and the scada group
# (issue P1-04).
if(EXISTS "${STAGE}/${UNITDIR}/scada-tagd.service")
  file(STRINGS "${STAGE}/${UNITDIR}/scada-tagd.service" tagd_unit)
  foreach(line IN ITEMS
      "User=scada-tagd" "Group=scada-tagd" "SupplementaryGroups=scada"
      "CapabilityBoundingSet=" "AmbientCapabilities=" "NoNewPrivileges=yes")
    list(FIND tagd_unit "${line}" position)
    if(position EQUAL -1)
      message(SEND_ERROR "scada-tagd.service lacks the line: ${line}")
    endif()
  endforeach()
  foreach(line IN LISTS tagd_unit)
    if(line MATCHES "^(PrivateIPC|PrivateUsers|DynamicUser)=")
      # Tag database contract, section 3.4.
      message(SEND_ERROR "scada-tagd.service must not set: ${line}")
    endif()
  endforeach()
endif()

# Nothing may be installed outside the layout.
file(GLOB top_level RELATIVE "${STAGE}" "${STAGE}/*")
foreach(entry IN LISTS top_level)
  if(NOT entry MATCHES "^(etc|usr|var)$")
    message(SEND_ERROR "unexpected top-level entry: ${entry}")
  endif()
endforeach()

# Nothing is set-user-id or set-group-id (decision D-208, C-1): the config
# commands run as root and refuse such a start, and no other program needs
# it. The store's set-group-id directories are made at boot by tmpfiles, not
# installed. `find` and `-perm` are POSIX.
execute_process(
  COMMAND find "${STAGE}" ( -perm -4000 -o -perm -2000 )
  OUTPUT_VARIABLE setuid
  ERROR_VARIABLE find_error
  RESULT_VARIABLE find_result)
if(NOT find_result EQUAL 0)
  message(SEND_ERROR "find over the staged tree failed: ${find_error}")
elseif(NOT setuid STREQUAL "")
  message(SEND_ERROR
    "set-user-id or set-group-id entries in the staged tree:\n${setuid}")
endif()
