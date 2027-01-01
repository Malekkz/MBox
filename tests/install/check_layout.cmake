# Checks the staged tree at STAGE against the directory layout of reference
# 4.4. BINDIR, UNITDIR, SYSUSERSDIR and TMPFILESDIR are relative to STAGE;
# SERIAL_GROUP is the build's SCADA_SERIAL_GROUP (empty: none);
# IO_MEMLOCK, NOFILE_FLOOR, IO_LOG_INTERVAL and IO_LOG_BURST are the values
# of cmake/ScadaUnitLimits.cmake for scada-io's unit; SYSCTL is the build's
# SCADA_INSTALL_SYSCTL and SYSCTLDIR its SCADA_INSTALL_SYSCTLDIR (D-414);
# GPIO_GROUP and IIO_GROUP its SCADA_GPIO_GROUP and SCADA_IIO_GROUP (empty:
# none);
# UNITS is the list of service units, ONESHOT_UNITS that of the boot
# oneshots; LIBEXECDIR and PRESETDIR are relative to STAGE too.

# A script run with -P starts with old policies; IN_LIST needs 3.3's, and
# this also ends the CMP0007 warnings of the list() calls below.
cmake_policy(VERSION 3.21)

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
  # A process of 12.2 has its user in scada-processes.conf (below).
  if(NOT EXISTS "${STAGE}/${SYSUSERSDIR}/${service}.conf")
    file(STRINGS "${STAGE}/${SYSUSERSDIR}/scada-processes.conf" own
      REGEX "^u ${service} ")
    if(NOT own)
      message(SEND_ERROR "no system user for ${service}")
    endif()
  endif()
endforeach()

# Test tools are not part of the product image (decision D-41).
foreach(tool IN ITEMS scada-sim scada-modbus-sim scada-io-sim)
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
    "d /var/lib/scada/retain 2750 scada-tagd scada -"
    "d /run/scada/tagd 0750 scada-tagd scada -")
  if(NOT tmpfiles_lines STREQUAL expected_tmpfiles)
    message(SEND_ERROR
      "scada-tagd.conf does not create /dev/shm/scada, /var/lib/scada/retain and /run/scada/tagd as the contracts require: ${tmpfiles_lines}")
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
expect_file("${LIBEXECDIR}/scada-conf")
expect_file("usr/share/scada/initial-tree/system.yaml")
if(NOT ONESHOT_UNITS STREQUAL
   "scada-conf-recover.service;scada-conf-observe.service")
  message(SEND_ERROR "unexpected oneshot units: ${ONESHOT_UNITS}")
endif()

# The settings of `unit` (lines `key=value`, comments left out) as the list
# `<prefix>_keys` and one variable `<prefix>_<key>` per key. A key a unit
# sets twice fails: a later line would override what the checks read. The
# settings of the unit read before under the same prefix are cleared first,
# so that none of them passes for this unit's.
function(read_unit unit prefix)
  foreach(key IN LISTS ${prefix}_keys)
    unset(${prefix}_${key} PARENT_SCOPE)
    unset(${prefix}_${key})
  endforeach()
  file(STRINGS "${STAGE}/${UNITDIR}/${unit}" lines REGEX "^[A-Za-z]+=")
  set(keys "")
  foreach(line IN LISTS lines)
    string(REGEX MATCH "^([A-Za-z]+)=(.*)$" matched "${line}")
    set(key "${CMAKE_MATCH_1}")
    set(value "${CMAKE_MATCH_2}")
    # After= may be split over lines; every other key is set once.
    if(key IN_LIST keys AND NOT key STREQUAL "After")
      message(SEND_ERROR "${unit} sets ${key} more than once")
    endif()
    if(key IN_LIST keys)
      set(${prefix}_${key} "${${prefix}_${key}} ${value}")
    else()
      list(APPEND keys "${key}")
      set(${prefix}_${key} "${value}")
    endif()
  endforeach()
  set(${prefix}_keys "${keys}" PARENT_SCOPE)
  foreach(key IN LISTS keys)
    set(${prefix}_${key} "${${prefix}_${key}}" PARENT_SCOPE)
  endforeach()
endfunction()

# `unit` sets `key` to exactly `value`.
function(expect_setting unit prefix key value)
  if(NOT key IN_LIST ${prefix}_keys)
    message(SEND_ERROR "${unit} lacks ${key}=${value}")
  elseif(NOT "${${prefix}_${key}}" STREQUAL "${value}")
    message(SEND_ERROR
      "${unit} sets ${key}=${${prefix}_${key}}, not ${key}=${value}")
  endif()
endfunction()

# One mount and PID namespace with every process that checks (13.1, D-203),
# root so that the children can drop to scada-check, the network as the
# host's, no hard dependency, and no system call filter (the check children
# need execveat, close_range and prctl, and 13 gives none); --recover is not
# restarted (13).
set(forbidden_keys
  PrivatePIDs PrivateMounts PrivateUsers PrivateNetwork PrivateIPC
  DynamicUser User Group RuntimeDirectory TemporaryFileSystem BindPaths
  BindReadOnlyPaths RootDirectory RootImage MountNamespacePath Requires
  Requisite BindsTo PartOf SystemCallFilter)
set(recover_forbidden_keys ${forbidden_keys} Restart RestartSec
  RestartPreventExitStatus StartLimitIntervalSec StartLimitBurst)
set(observe_forbidden_keys ${forbidden_keys})
set(shared_settings
  "Type=oneshot" "RemainAfterExit=yes" "NoNewPrivileges=yes"
  "CapabilityBoundingSet=CAP_SETUID CAP_SETGID CAP_CHOWN CAP_FOWNER CAP_FSETID CAP_DAC_OVERRIDE CAP_KILL"
  "AmbientCapabilities=" "ProtectSystem=strict"
  "ReadWritePaths=/var/lib/scada/conf /run/scada" "PrivateTmp=yes")
set(recover_settings ${shared_settings}
  "ExecStart=/${LIBEXECDIR}/scada-conf --recover"
  "After=systemd-sysusers.service systemd-tmpfiles-setup.service"
  "WantedBy=multi-user.target")
set(observe_settings ${shared_settings}
  "ExecStart=/${LIBEXECDIR}/scada-conf --observe"
  "After=systemd-sysusers.service systemd-tmpfiles-setup.service scada-conf-recover.service scada-tagd.service"
  "Wants=scada-tagd.service" "Restart=on-failure" "RestartSec=5s"
  "RestartPreventExitStatus=2 3 4 5" "StartLimitIntervalSec=600"
  "StartLimitBurst=5" "WantedBy=multi-user.target")
foreach(oneshot IN ITEMS recover observe)
  set(unit "scada-conf-${oneshot}.service")
  expect_file("${UNITDIR}/${unit}")
  if(NOT EXISTS "${STAGE}/${UNITDIR}/${unit}")
    continue()
  endif()
  read_unit("${unit}" u)
  foreach(setting IN LISTS ${oneshot}_settings)
    string(REGEX MATCH "^([A-Za-z]+)=(.*)$" matched "${setting}")
    expect_setting("${unit}" u "${CMAKE_MATCH_1}" "${CMAKE_MATCH_2}")
  endforeach()
  foreach(key IN LISTS ${oneshot}_forbidden_keys)
    if(key IN_LIST u_keys)
      message(SEND_ERROR "${unit} must not set ${key}=")
    endif()
  endforeach()
  if(NOT u_TimeoutStartSec MATCHES "^[1-9][0-9]*s$")
    message(SEND_ERROR "${unit} has no start timeout in seconds")
  endif()
endforeach()

# Every service is ordered after the recovery of the store, and only
# ordered: a dependency would start a failed recovery again at each of the
# service's restarts (13; D-219). Every service but scada-tagd is ordered
# after scada-tagd, and only ordered, so that it stops first (D-297, D-227).
# No service unit sets a dependency at all, and no swap.
set(dependency_keys Wants Requires Requisite BindsTo PartOf Upholds)
foreach(unit IN LISTS UNITS)
  if(EXISTS "${STAGE}/${UNITDIR}/${unit}")
    read_unit("${unit}" s)
    if(NOT s_After MATCHES "(^| )scada-conf-recover\\.service( |$)")
      message(SEND_ERROR "${unit} is not ordered after scada-conf-recover")
    endif()
    if(NOT unit STREQUAL "scada-tagd.service" AND
       NOT s_After MATCHES "(^| )scada-tagd\\.service( |$)")
      message(SEND_ERROR "${unit} is not ordered after scada-tagd (D-297)")
    endif()
    foreach(key IN LISTS dependency_keys)
      if(key IN_LIST s_keys)
        message(SEND_ERROR "${unit} must not set ${key}= (D-227, D-297)")
      endif()
    endforeach()
    expect_setting("${unit}" s MemorySwapMax 0)
    # One restart limit for every service, scada-tagd included (reference
    # 14.4, D-321).
    expect_setting("${unit}" s StartLimitIntervalSec 600)
    expect_setting("${unit}" s StartLimitBurst 5)
    expect_setting("${unit}" s RestartSec 5s)
  endif()
endforeach()
# Nor does a drop-in of a service unit set a dependency on scada-tagd, or
# an empty After=, which would erase the unit's ordering.
file(GLOB_RECURSE service_dropins RELATIVE "${STAGE}/${UNITDIR}"
  "${STAGE}/${UNITDIR}/scada-*.service.d/*.conf")
foreach(dropin IN LISTS service_dropins)
  file(STRINGS "${STAGE}/${UNITDIR}/${dropin}" empty_after
    REGEX "^After=[ \t]*$")
  if(empty_after)
    message(SEND_ERROR
      "the drop-in ${dropin} has an empty After=, which clears the ordering (D-297)")
  endif()
  file(STRINGS "${STAGE}/${UNITDIR}/${dropin}" dependency_lines
    REGEX "^(Wants|Requires|Requisite|BindsTo|PartOf|Upholds)=.*scada-tagd")
  if(dependency_lines)
    message(SEND_ERROR
      "the drop-in ${dropin} sets a dependency on scada-tagd (D-227): ${dependency_lines}")
  endif()
  # The restart limit is the template's alone (D-321): no drop-in loosens,
  # tightens or removes it, under the key's old name either.
  file(STRINGS "${STAGE}/${UNITDIR}/${dropin}" limit_lines
    REGEX "^(StartLimitIntervalSec|StartLimitInterval|StartLimitBurst|RestartSec)=")
  if(limit_lines)
    message(SEND_ERROR
      "the drop-in ${dropin} sets the restart limit (D-321): ${limit_lines}")
  endif()
endforeach()

# The resource limits (D-297): unit-limits.json (configuration schemas
# CW-1015) names every service unit and nothing else, and each unit sets
# exactly the limits of its entry. A unit sets no other Limit*= key.
set(limits_file "usr/share/scada/unit-limits.json")
expect_file("${limits_file}")
set(limits_json "")
if(EXISTS "${STAGE}/${limits_file}")
  file(READ "${STAGE}/${limits_file}" limits_json)
  string(JSON limits_format ERROR_VARIABLE json_error
    GET "${limits_json}" format)
  string(JSON limits_units_type ERROR_VARIABLE units_error
    TYPE "${limits_json}" units)
  if(json_error OR NOT limits_format STREQUAL "1")
    message(SEND_ERROR "${limits_file} is not of format 1: ${json_error}")
    set(limits_json "")
  elseif(units_error OR NOT limits_units_type STREQUAL "OBJECT")
    message(SEND_ERROR "${limits_file} has no object units: ${units_error}")
    set(limits_json "")
  endif()
endif()
if(NOT limits_json STREQUAL "")
  set(services "")
  foreach(unit IN LISTS UNITS)
    string(REGEX REPLACE "\\.service$" "" service "${unit}")
    list(APPEND services "${service}")
  endforeach()
  string(JSON listed_count LENGTH "${limits_json}" units)
  set(listed "")
  if(listed_count GREATER 0)
    math(EXPR last "${listed_count} - 1")
    foreach(index RANGE ${last})
      string(JSON name MEMBER "${limits_json}" units ${index})
      list(APPEND listed "${name}")
      if(NOT name IN_LIST services)
        message(SEND_ERROR "${limits_file} lists ${name}, which has no unit")
      endif()
    endforeach()
  endif()
  foreach(service IN LISTS services)
    if(NOT service IN_LIST listed)
      message(SEND_ERROR "${limits_file} does not list ${service}")
      continue()
    endif()
    string(JSON entry_type TYPE "${limits_json}" units "${service}")
    if(NOT entry_type STREQUAL "OBJECT")
      message(SEND_ERROR "${limits_file}: ${service} is not an object")
      continue()
    endif()
    string(JSON entry_count LENGTH "${limits_json}" units "${service}")
    set(entry_keys "")
    if(entry_count GREATER 0)
      math(EXPR last "${entry_count} - 1")
      foreach(index RANGE ${last})
        string(JSON key MEMBER "${limits_json}" units "${service}" ${index})
        list(APPEND entry_keys "${key}")
      endforeach()
    endif()
    if(NOT EXISTS "${STAGE}/${UNITDIR}/${service}.service")
      continue()
    endif()
    read_unit("${service}.service" s)
    foreach(key IN LISTS s_keys)
      if(key MATCHES "^Limit" AND NOT key MATCHES "^Limit(RTPRIO|MEMLOCK|NOFILE)$")
        message(SEND_ERROR "${service}.service sets ${key}=, which the limits table does not hold")
      endif()
    endforeach()
    foreach(pair IN ITEMS "rtprio|LimitRTPRIO" "memlock_bytes|LimitMEMLOCK"
                          "nofile|LimitNOFILE")
      string(REPLACE "|" ";" pair "${pair}")
      list(GET pair 0 json_key)
      list(GET pair 1 unit_key)
      list(REMOVE_ITEM entry_keys "${json_key}")
      string(JSON expected ERROR_VARIABLE absent
        GET "${limits_json}" units "${service}" "${json_key}")
      if(absent)
        if(unit_key IN_LIST s_keys)
          message(SEND_ERROR "${service}.service sets ${unit_key}=${s_${unit_key}}; ${limits_file} has no ${json_key} for it")
        endif()
        continue()
      endif()
      # A number, not a string that reads like one ("98").
      string(JSON value_type TYPE "${limits_json}" units "${service}" "${json_key}")
      if(NOT value_type STREQUAL "NUMBER")
        message(SEND_ERROR "${limits_file}: ${service} ${json_key} is a ${value_type}, not a number")
      elseif(NOT expected MATCHES "^[1-9][0-9]*$")
        message(SEND_ERROR "${limits_file}: ${service} ${json_key} is not a positive integer: ${expected}")
      else()
        expect_setting("${service}.service" s "${unit_key}" "${expected}")
      endif()
    endforeach()
    if(entry_keys)
      message(SEND_ERROR "${limits_file}: ${service} has unknown keys: ${entry_keys}")
    endif()
  endforeach()
  # scada-io's entry (#107 107-e2, D-414): the top of realtime.io_priority,
  # the memory-lock limit of D-312, and at least the descriptor floor.
  if("scada-io" IN_LIST listed)
    foreach(pair IN ITEMS "rtprio|98" "memlock_bytes|${IO_MEMLOCK}")
      string(REPLACE "|" ";" pair "${pair}")
      list(GET pair 0 json_key)
      list(GET pair 1 expected)
      string(JSON value ERROR_VARIABLE absent
        GET "${limits_json}" units scada-io "${json_key}")
      if(absent OR NOT value STREQUAL expected)
        message(SEND_ERROR "${limits_file}: scada-io ${json_key} is not ${expected} (D-414): ${value}")
      endif()
    endforeach()
    string(JSON nofile ERROR_VARIABLE absent GET "${limits_json}" units scada-io nofile)
    if(absent OR NOT nofile MATCHES "^[1-9][0-9]*$" OR nofile LESS NOFILE_FLOOR)
      message(SEND_ERROR "${limits_file}: scada-io nofile is below ${NOFILE_FLOOR} or missing (D-414): ${nofile}")
    endif()
  endif()
endif()

# journald's rate limit (D-314): every driver unit (`scada-drv-*`) pins it
# to the default its record budget was sized for, scada-io's unit to its
# largest reopen burst (D-399, D-414), and no other unit sets it; nor does
# an installed drop-in, which could lower or disable the pin.
# That at least one driver unit is staged is checked below, with the
# drivers' drop-in.
set(driver_units ${UNITS})
list(FILTER driver_units INCLUDE REGEX "^scada-drv-.+\\.service$")
foreach(dropin IN LISTS service_dropins)
  file(STRINGS "${STAGE}/${UNITDIR}/${dropin}" rate_lines
    REGEX "^LogRateLimit")
  if(rate_lines)
    message(SEND_ERROR
      "the drop-in ${dropin} sets journald's rate limit (D-314): ${rate_lines}")
  endif()
endforeach()
foreach(unit IN LISTS UNITS)
  if(NOT EXISTS "${STAGE}/${UNITDIR}/${unit}")
    continue()
  endif()
  read_unit("${unit}" j)
  if(unit IN_LIST driver_units)
    expect_setting("${unit}" j LogRateLimitIntervalSec 30s)
    expect_setting("${unit}" j LogRateLimitBurst 10000)
  elseif(unit STREQUAL "scada-io.service")
    expect_setting("${unit}" j LogRateLimitIntervalSec "${IO_LOG_INTERVAL}")
    expect_setting("${unit}" j LogRateLimitBurst "${IO_LOG_BURST}")
  else()
    foreach(key IN ITEMS LogRateLimitIntervalSec LogRateLimitBurst)
      if(key IN_LIST j_keys)
        message(SEND_ERROR "${unit} sets ${key}=, which only a driver unit and scada-io's pin (D-314, D-414)")
      endif()
    endforeach()
  endif()
endforeach()

# The preset enables both oneshots, so that a package or `systemctl preset`
# turns them on (D-219).
expect_file("${PRESETDIR}/50-scada.preset")
if(EXISTS "${STAGE}/${PRESETDIR}/50-scada.preset")
  file(STRINGS "${STAGE}/${PRESETDIR}/50-scada.preset" preset_lines
    REGEX "^[^#]")
  set(expected_preset
    "enable scada-conf-recover.service" "enable scada-conf-observe.service")
  if(NOT preset_lines STREQUAL expected_preset)
    message(SEND_ERROR
      "50-scada.preset does not enable both oneshots: ${preset_lines}")
  endif()
endif()

# Every process of configuration schemas 12.2 has its system user, defined
# once (12.2: the install tree creates them all, from phase 2 on).
expect_file("${SYSUSERSDIR}/scada-processes.conf")
file(GLOB sysusers_files "${STAGE}/${SYSUSERSDIR}/*.conf")
set(defined_users "")
foreach(path IN LISTS sysusers_files)
  file(STRINGS "${path}" user_lines REGEX "^u ")
  foreach(line IN LISTS user_lines)
    string(REGEX REPLACE "^u ([^ ]+) .*$" "\\1" user "${line}")
    if(user IN_LIST defined_users)
      message(SEND_ERROR "the user ${user} is defined twice")
    endif()
    list(APPEND defined_users "${user}")
  endforeach()
endforeach()
foreach(user IN ITEMS scada-tagd scada-control scada-cmd scada-alarm
                      scada-hist scada-api scada-audit scada-io
                      scada-drv-modbus)
  if(NOT user IN_LIST defined_users)
    message(SEND_ERROR "no system user ${user} (configuration schemas 12.2)")
  endif()
endforeach()

# scada-io, its stop step and its unit are installed together (#107 107-e2,
# D-414; D-305's install gate): the program among the programs, the stop
# step among those only a unit runs, and nowhere else.
expect_file("${BINDIR}/scada-io")
expect_file("${LIBEXECDIR}/scada-io-safe")
expect_file("${UNITDIR}/scada-io.service")
foreach(path IN ITEMS "${BINDIR}/scada-io-safe" "${LIBEXECDIR}/scada-io")
  if(EXISTS "${STAGE}/${path}")
    message(SEND_ERROR "${path} is installed; scada-io belongs in ${BINDIR} and its stop step in ${LIBEXECDIR} only (D-414)")
  endif()
endforeach()
if(EXISTS "${STAGE}/${UNITDIR}/scada-io.service")
  read_unit("scada-io.service" io)
  expect_setting("scada-io.service" io ExecStart
    "/${BINDIR}/scada-io --store /var/lib/scada/conf")
  # Each real-time thread raises itself; no unit sets the scheduler
  # (D-349). Checked for every unit and drop-in below.
endif()
# Exactly the three drop-ins, so that no other one changes the stop, its
# step or the runtime directory unseen; each holds exactly these settings.
# A device group's drop-in is there exactly when the build names the group
# (GPIO_GROUP, IIO_GROUP: SCADA_GPIO_GROUP and SCADA_IIO_GROUP), holding that
# group and nothing else (107-e2b's Q4).
file(GLOB io_dropins RELATIVE "${STAGE}/${UNITDIR}/scada-io.service.d"
  "${STAGE}/${UNITDIR}/scada-io.service.d/*")
list(SORT io_dropins)
set(io_expected_dropins environment.conf)
if(NOT "${GPIO_GROUP}" STREQUAL "")
  list(APPEND io_expected_dropins gpio-group.conf)
endif()
if(NOT "${IIO_GROUP}" STREQUAL "")
  list(APPEND io_expected_dropins iio-group.conf)
endif()
list(APPEND io_expected_dropins runtime.conf stop.conf)
if(NOT io_dropins STREQUAL io_expected_dropins)
  message(SEND_ERROR "scada-io.service.d holds ${io_dropins}, not ${io_expected_dropins} (D-414)")
endif()
foreach(kind IN ITEMS gpio iio)
  string(TOUPPER "${kind}" upper)
  set(path "${STAGE}/${UNITDIR}/scada-io.service.d/${kind}-group.conf")
  if(EXISTS "${path}")
    file(STRINGS "${path}" settings REGEX "^[^#]")
    if(NOT settings STREQUAL "[Service];SupplementaryGroups=${${upper}_GROUP}")
      message(SEND_ERROR "scada-io.service.d/${kind}-group.conf is not SupplementaryGroups=${${upper}_GROUP}: ${settings}")
    endif()
  endif()
endforeach()
# The unit restricts no device today (no PrivateDevices=, DevicePolicy= or
# ProtectKernelTunables=, 107-e2b's Q4). scada-io must reach its GPIO and
# IIO devices whatever a drop-in adds (the systems reviewer's conditions on
# PR 693, D-415):
# - PrivateDevices=yes is refused outright, in the unit or any drop-in: it
#   gives a private /dev with no gpiochip or iio nodes, which DeviceAllow=
#   cannot bring back;
# - ProtectKernelTunables=yes is refused: it makes /sys read-only, and an
#   IIO device is written through sysfs;
# - any DeviceAllow= line turns the allow-list on, even under
#   DevicePolicy=auto, as DevicePolicy=closed or strict does: then both
#   `DeviceAllow=char-gpiochip rw` and `DeviceAllow=char-iio rw` are
#   required (iio always: this check cannot know whether a tree uses it).
set(io_unit_files "${STAGE}/${UNITDIR}/scada-io.service")
foreach(dropin IN LISTS io_dropins)
  list(APPEND io_unit_files "${STAGE}/${UNITDIR}/scada-io.service.d/${dropin}")
endforeach()
# Read in systemd's order (the unit, then its drop-ins sorted), each value
# lower-cased, since systemd takes a boolean or a policy in any case (the
# systems reviewer on PR 693: `PrivateDevices=Yes` is yes); an empty
# `DeviceAllow=` empties the list before it, as systemd does. Whether the
# unit restricts devices is read from the final state (the systems
# reviewer's nit on PR 693): the last DevicePolicy= given, and whether any
# DeviceAllow= line is left; a list emptied with nothing after it is no
# allow-list, and restricts nothing.
set(io_policy_restricts FALSE)
set(io_allowed "")
foreach(path IN LISTS io_unit_files)
  if(NOT EXISTS "${path}")
    continue()
  endif()
  file(STRINGS "${path}" settings
    REGEX "^(PrivateDevices|ProtectKernelTunables|DevicePolicy|DeviceAllow)=")
  foreach(line IN LISTS settings)
    string(FIND "${line}" "=" equals)
    string(SUBSTRING "${line}" 0 ${equals} key)
    math(EXPR value_start "${equals} + 1")
    string(SUBSTRING "${line}" ${value_start} -1 value)
    string(STRIP "${value}" value)
    string(TOLOWER "${value}" lowered)
    if(key MATCHES "^(PrivateDevices|ProtectKernelTunables)$"
       AND lowered MATCHES "^(yes|true|on|1)$")
      message(SEND_ERROR "scada-io's unit may not set ${line}: it hides its "
        "GPIO or IIO devices (D-415)")
    elseif(key STREQUAL "DevicePolicy")
      if(lowered MATCHES "^(closed|strict)$")
        set(io_policy_restricts TRUE)
      else()
        set(io_policy_restricts FALSE)
      endif()
    elseif(key STREQUAL "DeviceAllow")
      if(value STREQUAL "")
        set(io_allowed "")
      else()
        list(APPEND io_allowed "DeviceAllow=${value}")
      endif()
    endif()
  endforeach()
endforeach()
if(io_policy_restricts OR io_allowed)
  foreach(line IN ITEMS "DeviceAllow=char-gpiochip rw" "DeviceAllow=char-iio rw")
    if(NOT line IN_LIST io_allowed)
      message(SEND_ERROR "scada-io's unit restricts devices without ${line} (107-e2b's Q4, D-415)")
    endif()
  endforeach()
endif()
foreach(pair IN ITEMS
    "stop.conf|[Service];RestartPreventExitStatus=5;TimeoutStopSec=20s;KillMode=mixed;ExecStopPost=/${LIBEXECDIR}/scada-io-safe --store /var/lib/scada/conf --runtime-dir /run/scada-io"
    "runtime.conf|[Service];RuntimeDirectory=scada-io;RuntimeDirectoryMode=0750;RuntimeDirectoryPreserve=restart"
    "environment.conf|[Service];Environment=MALLOC_ARENA_MAX=1")
  string(FIND "${pair}" "|" bar)
  string(SUBSTRING "${pair}" 0 ${bar} dropin)
  math(EXPR rest "${bar} + 1")
  string(SUBSTRING "${pair}" ${rest} -1 expected)
  set(path "${STAGE}/${UNITDIR}/scada-io.service.d/${dropin}")
  if(EXISTS "${path}")
    file(STRINGS "${path}" settings REGEX "^[^#]")
    if(NOT settings STREQUAL expected)
      message(SEND_ERROR "scada-io.service.d/${dropin} is not ${expected} (D-414): ${settings}")
    endif()
  endif()
endforeach()
# One descriptor limit (#107 107-e2b, D-414): the limit the staged scada-io
# says this build installs, which its check mode compares with (CW-1015), is
# the unit's LimitNOFILE and unit-limits.json's nofile.
if(EXISTS "${STAGE}/${BINDIR}/scada-io" AND
   EXISTS "${STAGE}/${UNITDIR}/scada-io.service")
  execute_process(COMMAND "${STAGE}/${BINDIR}/scada-io" --help
    OUTPUT_VARIABLE io_help RESULT_VARIABLE io_help_status)
  string(REPLACE "\n" " " io_help "${io_help}")
  if(NOT io_help_status EQUAL 0 OR
     NOT io_help MATCHES "allows ([0-9]+) file descriptors")
    message(SEND_ERROR "scada-io --help does not state the descriptor limit this build installs")
  else()
    set(io_program_nofile "${CMAKE_MATCH_1}")
    file(STRINGS "${STAGE}/${UNITDIR}/scada-io.service" io_nofile_lines
      REGEX "^LimitNOFILE=")
    string(REGEX REPLACE "^LimitNOFILE=" "" io_unit_nofile "${io_nofile_lines}")
    set(io_json_nofile "")
    if(NOT limits_json STREQUAL "")
      string(JSON io_json_nofile ERROR_VARIABLE ignored
        GET "${limits_json}" units scada-io nofile)
    endif()
    if(NOT io_program_nofile STREQUAL io_unit_nofile OR
       NOT io_program_nofile STREQUAL io_json_nofile)
      message(SEND_ERROR "the descriptor limits disagree: scada-io says ${io_program_nofile}, its unit ${io_unit_nofile}, unit-limits.json ${io_json_nofile} (D-414)")
    endif()
  endif()
endif()

# D-359's condition, stated on its own: the stop's bound is at least 20 s.
if(EXISTS "${STAGE}/${UNITDIR}/scada-io.service.d/stop.conf")
  file(STRINGS "${STAGE}/${UNITDIR}/scada-io.service.d/stop.conf"
    stop_timeouts REGEX "^TimeoutStopSec=")
  foreach(line IN LISTS stop_timeouts)
    if(NOT line MATCHES "^TimeoutStopSec=([0-9]+)s$" OR CMAKE_MATCH_1 LESS 20)
      message(SEND_ERROR "scada-io's ${line} is under the 20 s of D-359")
    endif()
  endforeach()
endif()

# No unit or drop-in sets the scheduler (D-349): each real-time thread
# raises itself to SCHED_FIFO and the others run under the normal one.
file(GLOB_RECURSE scheduled RELATIVE "${STAGE}" "${STAGE}/${UNITDIR}/*")
foreach(path IN LISTS scheduled)
  file(STRINGS "${STAGE}/${path}" scheduler_lines
    REGEX "^[ \t]*CPUScheduling(Policy|Priority|ResetOnFork)[ \t]*=")
  if(scheduler_lines)
    message(SEND_ERROR "${path} sets the scheduler (D-349): ${scheduler_lines}")
  endif()
endforeach()

# scada-io's kernel setting (D-357, D-414): installed where systemd applies
# it at boot exactly when the build asks for it (SCADA_INSTALL_SYSCTL, the
# owner's choice), otherwise beside the other files for the integrator.
set(sysctl_applied "${SYSCTLDIR}/50-scada-io.conf")
set(sysctl_shipped "usr/share/scada/sysctl.d/50-scada-io.conf")
if(SYSCTL)
  set(sysctl_expected "${sysctl_applied}")
  set(sysctl_absent "${sysctl_shipped}")
else()
  set(sysctl_expected "${sysctl_shipped}")
  set(sysctl_absent "${sysctl_applied}")
endif()
expect_file("${sysctl_expected}")
if(EXISTS "${STAGE}/${sysctl_absent}")
  message(SEND_ERROR "${sysctl_absent} is installed with SCADA_INSTALL_SYSCTL=${SYSCTL} (D-414)")
endif()
if(EXISTS "${STAGE}/${sysctl_expected}")
  file(STRINGS "${STAGE}/${sysctl_expected}" sysctl_settings REGEX "^[^#]")
  if(NOT sysctl_settings STREQUAL "vm.compact_unevictable_allowed = 0")
    message(SEND_ERROR "${sysctl_expected} is not vm.compact_unevictable_allowed = 0 (D-357): ${sysctl_settings}")
  endif()
endif()

# The simulator state is test infrastructure (driver interface contract 14,
# D-307, D-309): nothing installed names SCADA_IO_SIM_STATE, so no installed
# scada-io or scada-io-safe ever maps it. Checked in every unit and drop-in,
# in every environment file a unit or drop-in names that the tree installs,
# and in everything installed under etc/. (Not the whole tree: a program
# that reads the variable names it too.)
set(sim_state_files "")
file(GLOB_RECURSE unit_files RELATIVE "${STAGE}" "${STAGE}/${UNITDIR}/*")
list(APPEND sim_state_files ${unit_files})
foreach(path IN LISTS unit_files)
  file(STRINGS "${STAGE}/${path}" environment_lines
    REGEX "^[ \t]*EnvironmentFile[ \t]*=")
  foreach(line IN LISTS environment_lines)
    string(REGEX REPLACE "^[ \t]*EnvironmentFile[ \t]*=[ \t]*-?/?" ""
      named "${line}")
    string(STRIP "${named}" named)
    if(named AND EXISTS "${STAGE}/${named}" AND
       NOT IS_DIRECTORY "${STAGE}/${named}")
      list(APPEND sim_state_files "${named}")
    endif()
  endforeach()
endforeach()
file(GLOB_RECURSE etc_files RELATIVE "${STAGE}" "${STAGE}/etc/*")
list(APPEND sim_state_files ${etc_files})
list(REMOVE_DUPLICATES sim_state_files)
foreach(path IN LISTS sim_state_files)
  file(STRINGS "${STAGE}/${path}" naming REGEX "SCADA_IO_SIM_STATE")
  if(naming)
    message(SEND_ERROR "${path} names SCADA_IO_SIM_STATE (D-309)")
  endif()
endforeach()

# scada-tagd's unit passes the version store, never a tag-set path
# (configuration schemas 13.5, D-227).
if(EXISTS "${STAGE}/${UNITDIR}/scada-tagd.service")
  file(STRINGS "${STAGE}/${UNITDIR}/scada-tagd.service" tagd_exec
    REGEX "^ExecStart=")
  if(NOT tagd_exec STREQUAL "ExecStart=/${BINDIR}/scada-tagd --store /var/lib/scada/conf")
    message(SEND_ERROR "scada-tagd's unit does not pass the version store: ${tagd_exec}")
  endif()
endif()

# scada-tagd may write the retain directory (contract, section 12).
expect_file("${UNITDIR}/scada-tagd.service.d/retain.conf")
if(EXISTS "${STAGE}/${UNITDIR}/scada-tagd.service.d/retain.conf")
  file(STRINGS "${STAGE}/${UNITDIR}/scada-tagd.service.d/retain.conf"
    retain_lines REGEX "^ReadWritePaths=")
  if(NOT retain_lines STREQUAL "ReadWritePaths=/var/lib/scada/retain")
    message(SEND_ERROR "the drop-in of scada-tagd does not allow writing /var/lib/scada/retain")
  endif()
endif()

# scada-tagd may write its refusal record (configuration schemas 13.5).
expect_file("${UNITDIR}/scada-tagd.service.d/refused.conf")
if(EXISTS "${STAGE}/${UNITDIR}/scada-tagd.service.d/refused.conf")
  file(STRINGS "${STAGE}/${UNITDIR}/scada-tagd.service.d/refused.conf"
    refused_lines REGEX "^[^#]")
  if(NOT refused_lines STREQUAL "[Service];ReadWritePaths=/run/scada/tagd")
    message(SEND_ERROR "the drop-in of scada-tagd does not allow writing /run/scada/tagd: ${refused_lines}")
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

# Every driver runs with one malloc arena (decision D-263, #329) and the heap
# growth pinned (D-268): the drop-in that systemd applies to each unit
# scada-drv-<protocol>.service.
expect_file("${UNITDIR}/scada-drv-.service.d/environment.conf")
if(EXISTS "${STAGE}/${UNITDIR}/scada-drv-.service.d/environment.conf")
  file(STRINGS "${STAGE}/${UNITDIR}/scada-drv-.service.d/environment.conf"
    driver_environment REGEX "^[^#]")
  set(expected_environment "[Service]" "Environment=MALLOC_ARENA_MAX=1"
    "Environment=MALLOC_TOP_PAD_=65536"
    "Environment=MALLOC_MMAP_THRESHOLD_=65536"
    "Environment=MALLOC_TRIM_THRESHOLD_=131072")
  if(NOT driver_environment STREQUAL expected_environment)
    message(SEND_ERROR "the drivers' drop-in is not ${expected_environment}: ${driver_environment}")
  endif()
endif()

# The serial device group (#106; D-288): the drop-in serial.conf beside
# environment.conf, so that it reaches the same units, exactly when the
# build names a group (SERIAL_GROUP), holding that group and nothing else.
set(serial_dropin "${STAGE}/${UNITDIR}/scada-drv-.service.d/serial.conf")
if("${SERIAL_GROUP}" STREQUAL "")
  if(EXISTS "${serial_dropin}")
    message(SEND_ERROR "a serial group drop-in in a tree built without SCADA_SERIAL_GROUP")
  endif()
elseif(NOT EXISTS "${serial_dropin}")
  message(SEND_ERROR "no serial group drop-in for SCADA_SERIAL_GROUP=${SERIAL_GROUP}")
else()
  file(STRINGS "${serial_dropin}" serial_settings REGEX "^[^#]")
  set(expected_serial "[Service]" "SupplementaryGroups=${SERIAL_GROUP}")
  if(NOT serial_settings STREQUAL expected_serial)
    message(SEND_ERROR "the serial group drop-in is not ${expected_serial}: ${serial_settings}")
  endif()
endif()

# The drop-in reaches each driver's unit (D-263's last step, slice e-2b of
# #105): by systemd's rule for unit names with dashes (systemd.unit(5),
# systemd 246 and newer), unit `a-b-c.service` also reads the drop-ins of
# `a-.service.d/` and `a-b-.service.d/`. Every installed unit
# `scada-drv-<protocol>.service` has `scada-drv-.service.d/` among those
# prefixes and so takes environment.conf, and there is at least one: the
# check would pass on no driver at all otherwise.
set(driver_units 0)
foreach(unit IN LISTS UNITS)
  if(NOT unit MATCHES "^scada-drv-[^/]+\\.service$")
    continue()
  endif()
  math(EXPR driver_units "${driver_units} + 1")
  string(REGEX REPLACE "\\.service$" "" stem "${unit}")
  string(REPLACE "-" ";" parts "${stem}")
  set(prefix "")
  set(reaches FALSE)
  list(LENGTH parts count)
  math(EXPR last "${count} - 2")
  if(last GREATER_EQUAL 0)
    foreach(index RANGE ${last})
      list(GET parts ${index} part)
      string(APPEND prefix "${part}-")
      if(prefix STREQUAL "scada-drv-" AND
         EXISTS "${STAGE}/${UNITDIR}/${prefix}.service.d/environment.conf")
        set(reaches TRUE)
      endif()
    endforeach()
  endif()
  if(NOT reaches)
    message(SEND_ERROR
      "${unit} does not take scada-drv-.service.d/environment.conf (D-263)")
  endif()
endforeach()
if(driver_units EQUAL 0)
  message(SEND_ERROR "no unit scada-drv-<protocol>.service is installed")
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

# scada-drv-modbus (decision D-257): its unit passes the version store; it
# has no dependency on scada-tagd (D-227), only the ordering every service
# has (D-297, above); its restarts back off and stop after a limit
# (reference 14.4); its stop is bounded; its memory is capped.
if(EXISTS "${STAGE}/${UNITDIR}/scada-drv-modbus.service")
  read_unit("scada-drv-modbus.service" m)
  expect_setting("scada-drv-modbus.service" m ExecStart
    "/${BINDIR}/scada-drv-modbus --store /var/lib/scada/conf")
  foreach(key IN ITEMS PrivateIPC PrivateUsers DynamicUser)
    if(key IN_LIST m_keys)
      # Tag database contract, section 3.4.
      message(SEND_ERROR "scada-drv-modbus.service must not set ${key}=")
    endif()
  endforeach()
  foreach(key IN ITEMS Wants Requires Requisite BindsTo PartOf)
    if("${m_${key}}" MATCHES "scada-tagd")
      message(SEND_ERROR "scada-drv-modbus.service must not set ${key}= on scada-tagd (D-227)")
    endif()
  endforeach()
endif()
foreach(dropin IN ITEMS stop memory)
  expect_file("${UNITDIR}/scada-drv-modbus.service.d/${dropin}.conf")
endforeach()
function(expect_modbus_dropin dropin expected)
  set(path "${STAGE}/${UNITDIR}/scada-drv-modbus.service.d/${dropin}.conf")
  if(EXISTS "${path}")
    file(STRINGS "${path}" lines REGEX "^[^#]")
    if(NOT lines STREQUAL expected)
      message(SEND_ERROR
        "the drop-in ${dropin}.conf of scada-drv-modbus is not ${expected}: ${lines}")
    endif()
  endif()
endfunction()
# 65 s: the 60 s write_timeout cap and the stop's margin (D-257, the owner's
# ruling of 2026-12-13 on #105).
expect_modbus_dropin(stop "[Service];TimeoutStopSec=65s;KillMode=mixed")
expect_modbus_dropin(memory "[Service];MemoryMax=768M")

# The time client's fragment (D-301, tag database contract 3.4): a regular
# file of mode 0644 whose only directive is `rtcsync`, alone on its line.
# Comments (`#`, `;`, `!`, `%`) and blank lines are not directives.
set(time_client "usr/share/scada/time-client/scada.conf")
expect_file("${time_client}")
if(EXISTS "${STAGE}/${time_client}" AND NOT IS_DIRECTORY "${STAGE}/${time_client}")
  execute_process(
    COMMAND find "${STAGE}/${time_client}" -type f -perm 0644
    OUTPUT_VARIABLE mode_ok
    RESULT_VARIABLE find_result)
  if(NOT find_result EQUAL 0 OR mode_ok STREQUAL "")
    message(SEND_ERROR "${time_client} is not a regular file of mode 0644")
  endif()
  file(STRINGS "${STAGE}/${time_client}" fragment_lines)
  set(directives "")
  foreach(line IN LISTS fragment_lines)
    string(STRIP "${line}" line)
    if(NOT line STREQUAL "" AND NOT line MATCHES "^[#;!%]")
      list(APPEND directives "${line}")
    endif()
  endforeach()
  if(NOT directives STREQUAL "rtcsync")
    message(SEND_ERROR
      "${time_client} must hold the one directive rtcsync, not: ${directives}")
  endif()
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
