# The limits table (#311, D-297, D-414) in script mode, with a test-only
# entry beside the real ones (scada_unit_limits_table).
# 1. scada_unit_limits takes priorities 1 to 99 and positive byte and
#    descriptor counts, one entry per service with at least one limit, made
#    before its unit is rendered, and refuses the rest; unit-limits.json
#    refuses an entry for a service that is not installed. The lines come
#    in one order whatever the order of the keywords.
# 1b. scada_unit_journal_lines pins journald's rate limit for a driver unit,
#    sets scada-io's own, and none for any other unit (D-314, D-414).
# 2. The unit of scada-hello rendered from the common template with an entry
#    (RTPRIO 98, MEMLOCK 1 MiB) is the staged unit plus exactly the two
#    Limit lines, and systemd-analyze verify takes it.
# 3. A copy of the staged tree with that unit and its unit-limits.json
#    passes check_layout.cmake, and fails it when the file and the unit
#    disagree or the file holds a limit as a string.
# MODULE_DIR is cmake/ of the source tree; COPY a scratch directory; the
# other variables are check_layout's.

cmake_policy(VERSION 3.21)
include("${MODULE_DIR}/ScadaInstall.cmake")

# 1. The entries, each refusal in a process of its own: a refusal is a
#    FATAL_ERROR.
# `calls` is the script after the include: calls of scada_unit_limits.
function(expect_entry label expect_taken calls)
  set(script "${COPY}-entry.cmake")
  file(WRITE "${script}"
    "cmake_policy(VERSION 3.21)\n"
    "include(\"${MODULE_DIR}/ScadaUnitLimits.cmake\")\n"
    "${calls}\n")
  execute_process(COMMAND "${CMAKE_COMMAND}" -P "${script}"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
  file(REMOVE "${script}")
  if(expect_taken AND NOT result EQUAL 0)
    message(SEND_ERROR "${label}: refused:\n${output}")
  elseif(NOT expect_taken AND result EQUAL 0)
    message(SEND_ERROR "${label}: taken")
  endif()
endfunction()
expect_entry("both limits" TRUE "scada_unit_limits(scada-x RTPRIO 98 MEMLOCK 1048576)")
expect_entry("priority 1" TRUE "scada_unit_limits(scada-x RTPRIO 1)")
expect_entry("priority 99" TRUE "scada_unit_limits(scada-x RTPRIO 99)")
expect_entry("memory only" TRUE "scada_unit_limits(scada-x MEMLOCK 1)")
expect_entry("memory of 15 digits" TRUE "scada_unit_limits(scada-x MEMLOCK 999999999999999)")
expect_entry("no limit" FALSE "scada_unit_limits(scada-x)")
expect_entry("priority 0" FALSE "scada_unit_limits(scada-x RTPRIO 0)")
expect_entry("priority 100" FALSE "scada_unit_limits(scada-x RTPRIO 100)")
expect_entry("priority 098" FALSE "scada_unit_limits(scada-x RTPRIO 098)")
expect_entry("memory 0" FALSE "scada_unit_limits(scada-x MEMLOCK 0)")
expect_entry("memory with a unit" FALSE "scada_unit_limits(scada-x MEMLOCK 1M)")
expect_entry("memory of 16 digits" FALSE "scada_unit_limits(scada-x MEMLOCK 1000000000000000)")
expect_entry("an empty priority" FALSE "scada_unit_limits(scada-x RTPRIO \"\" MEMLOCK 1)")
expect_entry("a priority with no value" FALSE "scada_unit_limits(scada-x MEMLOCK 1 RTPRIO)")
expect_entry("an unset variable for the priority" FALSE
  "unset(UNSET_PRIORITY)\nscada_unit_limits(scada-x RTPRIO \${UNSET_PRIORITY} MEMLOCK 1)")
expect_entry("the priority twice" FALSE "scada_unit_limits(scada-x RTPRIO 5 RTPRIO 7)")
expect_entry("the memory twice" FALSE "scada_unit_limits(scada-x MEMLOCK 1 MEMLOCK 2)")
expect_entry("unknown keyword" FALSE "scada_unit_limits(scada-x RTPRIO 98 TASKS 1024)")
expect_entry("descriptors only" TRUE "scada_unit_limits(scada-x NOFILE 65536)")
expect_entry("all three" TRUE "scada_unit_limits(scada-x NOFILE 1 RTPRIO 2 MEMLOCK 3)")
expect_entry("descriptors of 15 digits" TRUE "scada_unit_limits(scada-x NOFILE 999999999999999)")
expect_entry("descriptors 0" FALSE "scada_unit_limits(scada-x NOFILE 0)")
expect_entry("descriptors 065536" FALSE "scada_unit_limits(scada-x NOFILE 065536)")
expect_entry("descriptors as a range" FALSE "scada_unit_limits(scada-x NOFILE 1024:65536)")
expect_entry("descriptors infinity" FALSE "scada_unit_limits(scada-x NOFILE infinity)")
expect_entry("descriptors of 16 digits" FALSE "scada_unit_limits(scada-x NOFILE 1000000000000000)")
expect_entry("descriptors with no value" FALSE "scada_unit_limits(scada-x RTPRIO 5 NOFILE)")
expect_entry("descriptors twice" FALSE "scada_unit_limits(scada-x NOFILE 1 NOFILE 2)")
expect_entry("an entry after its unit is rendered" FALSE
  "set_property(GLOBAL APPEND PROPERTY SCADA_SERVICE_UNITS scada-x.service)\nscada_unit_limits(scada-x NOFILE 1)")
expect_entry("the real table" TRUE "scada_unit_limits_table()")

# The lines of an entry with all three limits, given in every order of
# their keywords, are the same: RTPRIO, MEMLOCK, NOFILE.
foreach(order IN ITEMS "RTPRIO 2 MEMLOCK 3 NOFILE 1" "NOFILE 1 MEMLOCK 3 RTPRIO 2"
                       "MEMLOCK 3 NOFILE 1 RTPRIO 2")
  set(script "${COPY}-order.cmake")
  file(WRITE "${script}"
    "cmake_policy(VERSION 3.21)\n"
    "include(\"${MODULE_DIR}/ScadaUnitLimits.cmake\")\n"
    "scada_unit_limits(scada-x ${order})\n"
    "scada_unit_limits_lines(scada-x lines)\n"
    "string(REPLACE \"\\n\" \"|\" lines \"\${lines}\")\n"
    "message(\"lines:\${lines}\")\n")
  execute_process(COMMAND "${CMAKE_COMMAND}" -P "${script}"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
  file(REMOVE "${script}")
  if(NOT output MATCHES "lines:LimitRTPRIO=2\\|LimitMEMLOCK=3\\|LimitNOFILE=1")
    message(SEND_ERROR "the lines of '${order}' are not RTPRIO, MEMLOCK, NOFILE:\n${output}")
  endif()
endforeach()
expect_entry("not a service name" FALSE "scada_unit_limits(io RTPRIO 98)")
expect_entry("unit-limits.json of the installed service" TRUE
  "scada_unit_limits(scada-x RTPRIO 98)\nscada_unit_limits_json(\"scada-w;scada-x\" json)")
expect_entry("unit-limits.json without the service" FALSE
  "scada_unit_limits(scada-x RTPRIO 98)\nscada_unit_limits_json(\"scada-w;scada-y\" json)")
expect_entry("two entries" FALSE
  "scada_unit_limits(scada-x RTPRIO 98)\nscada_unit_limits(scada-x MEMLOCK 1)")

# 1b. journald's pin (D-314): the two lines for a driver unit, none for any
#     other, a name that only starts like a driver's included.
foreach(pair IN ITEMS "scada-drv-modbus|TRUE" "scada-drv-x2|TRUE"
                      "scada-drv-Iec_104|TRUE" "scada-drv-a.b|TRUE"
                      "scada-tagd|FALSE" "scada-hello|FALSE" "scada-drv-|FALSE"
                      "scada-drvx|FALSE" "scada-io-safe|FALSE")
  string(REPLACE "|" ";" pair "${pair}")
  list(GET pair 0 name)
  list(GET pair 1 pinned)
  scada_unit_journal_lines("${name}" journal)
  if(pinned)
    set(expected "LogRateLimitIntervalSec=30s\nLogRateLimitBurst=10000")
  else()
    set(expected "")
  endif()
  if(NOT journal STREQUAL expected)
    message(SEND_ERROR "${name}: journald's lines are '${journal}', not '${expected}'")
  endif()
endforeach()
scada_unit_journal_lines(scada-io journal)
if(NOT journal STREQUAL "LogRateLimitIntervalSec=30s\nLogRateLimitBurst=${SCADA_IO_LOG_RATE_LIMIT_BURST}")
  message(SEND_ERROR "scada-io: journald's lines are '${journal}' (D-414)")
endif()

# 2. The rendered unit.
set(service scada-hello)
set(unit "${UNITDIR}/${service}.service")
scada_unit_limits(${service} RTPRIO 98 MEMLOCK 1048576)
file(REMOVE_RECURSE "${COPY}")
file(COPY "${STAGE}/" DESTINATION "${COPY}")
scada_render_service_unit(${service} "MBox build and service skeleton check"
  10 "/${BINDIR}/${service} --service" "${COPY}/${unit}")
file(STRINGS "${STAGE}/${unit}" staged_lines)
file(STRINGS "${COPY}/${unit}" rendered_lines)
set(limit_lines ${rendered_lines})
list(FILTER limit_lines INCLUDE REGEX "^Limit")
if(NOT limit_lines STREQUAL "LimitRTPRIO=98;LimitMEMLOCK=1048576")
  message(SEND_ERROR "the rendered unit's limits are not LimitRTPRIO=98 and LimitMEMLOCK=1048576: ${limit_lines}")
endif()
list(FILTER rendered_lines EXCLUDE REGEX "^Limit")
list(FILTER staged_lines EXCLUDE REGEX "^$")
list(FILTER rendered_lines EXCLUDE REGEX "^$")
if(NOT rendered_lines STREQUAL staged_lines)
  message(SEND_ERROR "the rendered unit differs from the staged one beyond its limits")
endif()

find_program(SYSTEMD_ANALYZE systemd-analyze)
if(NOT SYSTEMD_ANALYZE)
  message(FATAL_ERROR
    "systemd-analyze was not found. It is needed to verify the unit.")
endif()
execute_process(
  COMMAND "${SYSTEMD_ANALYZE}" verify "--root=${COPY}" --recursive-errors=no
    "${COPY}/${unit}"
  RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
if(NOT result EQUAL 0 OR NOT output STREQUAL "")
  message(SEND_ERROR "systemd-analyze verify failed on the rendered unit:\n${output}")
endif()

# 3. The tree with that unit and its unit-limits.json.
set(limits "${COPY}/usr/share/scada/unit-limits.json")
set(services "")
foreach(each IN LISTS UNITS)
  string(REGEX REPLACE "\\.service$" "" each "${each}")
  list(APPEND services "${each}")
endforeach()
scada_unit_limits_json("${services}" json)
string(JSON rtprio GET "${json}" units ${service} rtprio)
string(JSON memlock GET "${json}" units ${service} memlock_bytes)
if(NOT rtprio STREQUAL "98" OR NOT memlock STREQUAL "1048576")
  message(SEND_ERROR "unit-limits.json holds ${rtprio} and ${memlock} for ${service}")
endif()

function(check_tree label expect_pass)
  execute_process(
    COMMAND "${CMAKE_COMMAND}"
      "-DSTAGE=${COPY}" "-DBINDIR=${BINDIR}" "-DLIBEXECDIR=${LIBEXECDIR}"
      "-DUNITDIR=${UNITDIR}" "-DSYSUSERSDIR=${SYSUSERSDIR}"
      "-DTMPFILESDIR=${TMPFILESDIR}" "-DPRESETDIR=${PRESETDIR}"
      "-DSERIAL_GROUP=${SERIAL_GROUP}"
      "-DUNITS=${UNITS}" "-DONESHOT_UNITS=${ONESHOT_UNITS}"
      "-DIO_MEMLOCK=${IO_MEMLOCK}" "-DNOFILE_FLOOR=${NOFILE_FLOOR}"
      "-DIO_LOG_INTERVAL=${IO_LOG_INTERVAL}" "-DIO_LOG_BURST=${IO_LOG_BURST}"
      "-DSYSCTL=${SYSCTL}" "-DSYSCTLDIR=${SYSCTLDIR}"
      "-DGPIO_GROUP=${GPIO_GROUP}" "-DIIO_GROUP=${IIO_GROUP}"
      -P "${CMAKE_CURRENT_LIST_DIR}/check_layout.cmake"
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE output)
  if(expect_pass AND NOT result EQUAL 0)
    message(SEND_ERROR "${label}: the layout check failed:\n${output}")
  elseif(NOT expect_pass AND result EQUAL 0)
    message(SEND_ERROR "${label}: the layout check passed it")
  endif()
endfunction()

check_tree("the staged file, the unit with limits" FALSE)
file(WRITE "${limits}" "${json}")
check_tree("the unit and its file" TRUE)
string(JSON other SET "${json}" units ${service} rtprio 90)
file(WRITE "${limits}" "${other}")
check_tree("another priority in the file" FALSE)
string(JSON other SET "${json}" units ${service} rtprio "\"98\"")
file(WRITE "${limits}" "${other}")
check_tree("the priority as a string in the file" FALSE)
string(JSON other REMOVE "${json}" units ${service} memlock_bytes)
file(WRITE "${limits}" "${other}")
check_tree("no memory limit in the file" FALSE)
string(JSON other SET "${json}" units ${service} tasks 1024)
file(WRITE "${limits}" "${other}")
check_tree("an unknown key in the file" FALSE)
string(JSON other SET "${json}" units ${service} nofile 1024)
file(WRITE "${limits}" "${other}")
check_tree("a descriptor limit in the file that the unit does not set" FALSE)
string(JSON other SET "${json}" units scada-io nofile 1024)
file(WRITE "${limits}" "${other}")
check_tree("scada-io's descriptor limit below the floor in the file" FALSE)
string(JSON other SET "${json}" units scada-other "{}")
file(WRITE "${limits}" "${other}")
check_tree("a service without a unit in the file" FALSE)
string(JSON other SET "${json}" format 2)
file(WRITE "${limits}" "${other}")
check_tree("format 2" FALSE)
file(REMOVE_RECURSE "${COPY}")
