# cmake -DSCADA_NM=<nm> -DSCADA_FILE=<binary> -DSCADA_FORBIDDEN=<a|b|...>
#       -P ForbidSymbols.cmake
#
# Fails if <binary> defines a symbol whose demangled name contains one of
# the FORBIDDEN texts. The link test of a driver executable (D-185; the
# review of 8a-3, Q5): the parser, the validator and the expansion of
# libscada-conf stay out of `scada-drv-*`, which link only the expanded
# file's reader.
foreach(variable SCADA_NM SCADA_FILE SCADA_FORBIDDEN)
  if(NOT ${variable})
    message(FATAL_ERROR "ForbidSymbols.cmake: ${variable} is not set")
  endif()
endforeach()
execute_process(
  COMMAND "${SCADA_NM}" -C --defined-only "${SCADA_FILE}"
  OUTPUT_VARIABLE symbols
  ERROR_VARIABLE errors
  RESULT_VARIABLE result)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "${SCADA_NM} failed on ${SCADA_FILE}: ${errors}")
endif()
if(symbols STREQUAL "")
  message(FATAL_ERROR "${SCADA_FILE} defines no symbol: nothing was checked")
endif()
string(REPLACE "|" ";" forbidden "${SCADA_FORBIDDEN}")
set(found "")
foreach(text IN LISTS forbidden)
  string(FIND "${symbols}" "${text}" at)
  if(NOT at EQUAL -1)
    list(APPEND found "${text}")
  endif()
endforeach()
if(found)
  list(JOIN found ", " names)
  message(FATAL_ERROR "${SCADA_FILE} defines forbidden symbols: ${names}")
endif()
message(STATUS "${SCADA_FILE}: none of ${SCADA_FORBIDDEN}")
