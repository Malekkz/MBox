# scada_test_timeout(<kind> <timeout> <out>)
#
# Sets <out> to the CTest limit, in seconds, of a test of <kind> (unit,
# integration or perf): the kind's own, or <timeout> when it is not empty.
# <timeout> may only lower the kind's limit, never raise it: a limit is there
# to fail a test that hangs, and is never a way to pass a slow one. A perf
# test's limit is at least 2.4 times its longest time on either CI runner,
# ARM64 or x86-64, rounded up to 30 s, and never below 120 s (decision
# D-270, #505).
# A configuration error for an unknown kind, or a <timeout> that is not whole
# seconds or is above the kind's limit.
function(scada_test_timeout kind timeout out)
  if(kind STREQUAL "unit")
    set(limit 60)
  elseif(kind STREQUAL "integration")
    set(limit 300)
  elseif(kind STREQUAL "perf")
    set(limit 600)
  else()
    message(FATAL_ERROR
      "scada_test_timeout: KIND must be unit, integration or perf, not '${kind}'")
  endif()
  if(NOT "${timeout}" STREQUAL "")
    if(NOT timeout MATCHES "^[1-9][0-9]*$" OR timeout GREATER limit)
      message(FATAL_ERROR "scada_test_timeout: TIMEOUT '${timeout}' must be "
        "whole seconds, at most the ${kind} limit of ${limit}")
    endif()
    set(limit ${timeout})
  endif()
  set(${out} ${limit} PARENT_SCOPE)
endfunction()
