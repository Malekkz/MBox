# The resource limits of the installed service units (#311, decision D-297).
#
# One table is the source of both a unit's `Limit*=` lines and the entry of
# /usr/share/scada/unit-limits.json that configuration checks read
# (configuration schemas CW-1015), so the two cannot disagree. A service
# without an entry gets no Limit lines: it keeps systemd's defaults, among
# them LimitRTPRIO=0, so it cannot take SCHED_FIFO, and the default
# LimitMEMLOCK.
#
# The module only defines functions and the table, so a script run with -P
# can include it (the render test, tests/install).

# The LimitMEMLOCK of scada-io's unit, in bytes (D-312, amended by #107
# 107-d2d-2, the Linux systems ruling): at least twice the highest VmLck peak
# of an event that holds two copies (a generation change, a live reload),
# measured in the perf build with MALLOC_ARENA_MAX=1 at the size limit with
# the most outputs, rounded up to the next 32 MiB. 107-e2's unit takes it
# from here, and scada-io-memory-perf-test fails a peak above half of it,
# so the two cannot disagree.
set(SCADA_IO_LIMIT_MEMLOCK_BYTES 301989888)  # 288 MiB

# scada_unit_limits(<service> [RTPRIO <priority>] [MEMLOCK <bytes>])
#
# Records the limits of the unit <service>.service: LimitRTPRIO, the highest
# SCHED_FIFO priority the process may take, from 1 to 99; LimitMEMLOCK, the
# bytes it may lock, a positive integer. A service has at most one entry, and
# an entry sets at least one limit.
function(scada_unit_limits service)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "RTPRIO;MEMLOCK" "")
  if(arg_UNPARSED_ARGUMENTS OR NOT service MATCHES "^scada-[a-z0-9-]+$"
     OR (NOT DEFINED arg_RTPRIO AND NOT DEFINED arg_MEMLOCK))
    message(FATAL_ERROR "scada_unit_limits(${service}): bad arguments")
  endif()
  # Before policy CMP0174 (CMake 3.31) cmake_parse_arguments drops a keyword
  # whose value is empty and keeps the last of a repeated one, so that
  # `RTPRIO ${UNSET}` would quietly leave a real-time process without its
  # limit. Each keyword given must appear once, with a value.
  if(arg_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR
      "scada_unit_limits(${service}): no value for ${arg_KEYWORDS_MISSING_VALUES}")
  endif()
  foreach(keyword IN ITEMS RTPRIO MEMLOCK)
    set(count 0)
    foreach(index RANGE 1 ${ARGC})
      if(index LESS ARGC AND "${ARGV${index}}" STREQUAL keyword)
        math(EXPR count "${count} + 1")
      endif()
    endforeach()
    if(count GREATER 1)
      message(FATAL_ERROR
        "scada_unit_limits(${service}): ${keyword} given more than once")
    elseif(count EQUAL 1 AND NOT DEFINED arg_${keyword})
      message(FATAL_ERROR
        "scada_unit_limits(${service}): no value for ${keyword}")
    endif()
  endforeach()
  # Leading zeros are refused: systemd and string(JSON) would read them
  # differently.
  if(DEFINED arg_RTPRIO AND
     NOT arg_RTPRIO MATCHES "^([1-9]|[1-8][0-9]|9[0-9])$")
    message(FATAL_ERROR
      "scada_unit_limits(${service}): RTPRIO must be 1 to 99, not '${arg_RTPRIO}'")
  endif()
  # At most 15 digits, so that CMake's integer arithmetic and JSON readers
  # hold it exactly.
  if(DEFINED arg_MEMLOCK AND NOT arg_MEMLOCK MATCHES "^[1-9][0-9]?[0-9]?[0-9]?[0-9]?[0-9]?[0-9]?[0-9]?[0-9]?[0-9]?[0-9]?[0-9]?[0-9]?[0-9]?[0-9]?$")
    message(FATAL_ERROR
      "scada_unit_limits(${service}): MEMLOCK must be a positive number of bytes, not '${arg_MEMLOCK}'")
  endif()
  get_property(known GLOBAL PROPERTY SCADA_UNIT_LIMITS_SERVICES)
  if(service IN_LIST known)
    message(FATAL_ERROR "scada_unit_limits(${service}): a second entry")
  endif()
  set_property(GLOBAL APPEND PROPERTY SCADA_UNIT_LIMITS_SERVICES "${service}")
  set_property(GLOBAL PROPERTY SCADA_UNIT_LIMITS_RTPRIO_${service} "${arg_RTPRIO}")
  set_property(GLOBAL PROPERTY SCADA_UNIT_LIMITS_MEMLOCK_${service} "${arg_MEMLOCK}")
endfunction()

# scada_unit_limits_lines(<service> <out-var>)
#
# Sets <out-var> to the `Limit*=` lines of the unit of <service>, one per
# line with no trailing newline, or to the empty string for a service
# without an entry.
function(scada_unit_limits_lines service out_var)
  get_property(rtprio GLOBAL PROPERTY SCADA_UNIT_LIMITS_RTPRIO_${service})
  get_property(memlock GLOBAL PROPERTY SCADA_UNIT_LIMITS_MEMLOCK_${service})
  set(lines "")
  if(NOT "${rtprio}" STREQUAL "")
    list(APPEND lines "LimitRTPRIO=${rtprio}")
  endif()
  if(NOT "${memlock}" STREQUAL "")
    list(APPEND lines "LimitMEMLOCK=${memlock}")
  endif()
  list(JOIN lines "\n" text)
  set(${out_var} "${text}" PARENT_SCOPE)
endfunction()

# scada_unit_limits_json(<services> <out-var>)
#
# Sets <out-var> to unit-limits.json for the services of the list
# <services>, every installed service: format 1, one object per service
# under "units", keyed by process name, holding "rtprio" and "memlock_bytes"
# (integers) for the limits its unit sets. An absent key means the unit does
# not set that limit. A service without an entry has an empty object, so a
# reader tells "no limits" from "not installed". An entry for a service not
# in <services> is refused: it would be a limit no unit carries.
function(scada_unit_limits_json services out_var)
  get_property(entries GLOBAL PROPERTY SCADA_UNIT_LIMITS_SERVICES)
  foreach(entry IN LISTS entries)
    if(NOT entry IN_LIST services)
      message(FATAL_ERROR
        "scada_unit_limits(${entry}): no such service is installed")
    endif()
  endforeach()
  set(json "{\"format\":1,\"units\":{}}")
  foreach(service IN LISTS services)
    set(entry "{}")
    get_property(rtprio GLOBAL PROPERTY SCADA_UNIT_LIMITS_RTPRIO_${service})
    get_property(memlock GLOBAL PROPERTY SCADA_UNIT_LIMITS_MEMLOCK_${service})
    if(NOT "${rtprio}" STREQUAL "")
      string(JSON entry SET "${entry}" rtprio "${rtprio}")
    endif()
    if(NOT "${memlock}" STREQUAL "")
      string(JSON entry SET "${entry}" memlock_bytes "${memlock}")
    endif()
    string(JSON json SET "${json}" units "${service}" "${entry}")
  endforeach()
  set(${out_var} "${json}\n" PARENT_SCOPE)
endfunction()

# The table. Phase 2 installs no real-time process: scada-io's entry comes
# with its unit (#107), RTPRIO 98, the top of realtime.io_priority
# (configuration schemas 2), and MEMLOCK sized as docs/install.md says.
# scada-control's comes with its real-time tier.

# The journald pin of the driver units (#475 b, D-314). A driver keeps its
# device, channel and exception records within 30 % to 40 % of journald's
# default rate limit (driver interface contract 11.3); the pin keeps that
# limit the one the budget was sized for, whatever a site's journald.conf
# says, so that a lower site-wide limit does not drop a driver's records
# (unrelated ones too) while the driver sees success. A driver unit is one
# named `scada-drv-<protocol>` (reference 4.2); no other unit gets it.
# Not in unit-limits.json: no configuration check reads it.
set(SCADA_DRIVER_LOG_RATE_LIMIT_INTERVAL "30s")
set(SCADA_DRIVER_LOG_RATE_LIMIT_BURST "10000")

# scada_unit_journal_lines(<service> <out-var>)
#
# Sets <out-var> to the `LogRateLimit*=` lines of the unit of <service>, one
# per line with no trailing newline: the pin for a driver unit, the empty
# string for any other.
function(scada_unit_journal_lines service out_var)
  set(text "")
  # Any name after the prefix, so that no driver is left out by its
  # spelling.
  if(service MATCHES "^scada-drv-.+$")
    set(text "LogRateLimitIntervalSec=${SCADA_DRIVER_LOG_RATE_LIMIT_INTERVAL}\nLogRateLimitBurst=${SCADA_DRIVER_LOG_RATE_LIMIT_BURST}")
  endif()
  set(${out_var} "${text}" PARENT_SCOPE)
endfunction()
