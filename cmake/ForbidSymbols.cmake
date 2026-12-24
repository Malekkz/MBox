# cmake -DSCADA_NM=<nm> -DSCADA_FILE=<binary> -DSCADA_FORBIDDEN=<a|b|...>
#       [-DSCADA_UNDEFINED_TOO=ON [-DSCADA_READELF=<readelf>]]
#       -P ForbidSymbols.cmake
#
# Fails if <binary> defines a symbol whose demangled name contains one of
# the FORBIDDEN texts; with SCADA_UNDEFINED_TOO, if it defines or references
# one, in its symbol table or its dynamic symbols, or (with
# -DSCADA_READELF=<readelf>) names one among the libraries it needs. Two
# uses:
# - the link test of a driver executable (D-185; the review of 8a-3, Q5):
#   the parser, the validator and the expansion of libscada-conf stay out of
#   `scada-drv-*`, which link only the expanded file's reader;
# - in the sanitizer builds, the children started under 13.1's limits have
#   no sanitizer runtime (#523, D-343). A shared runtime is only referenced,
#   hence SCADA_UNDEFINED_TOO.
foreach(variable SCADA_NM SCADA_FILE SCADA_FORBIDDEN)
  if(NOT ${variable})
    message(FATAL_ERROR "ForbidSymbols.cmake: ${variable} is not set")
  endif()
endforeach()
# Runs `tool arguments... SCADA_FILE` and appends its output to `symbols`;
# a failure of the tool fails the check.
macro(scada_read_binary tool)
  execute_process(
    COMMAND "${tool}" ${ARGN} "${SCADA_FILE}"
    OUTPUT_VARIABLE read_output
    ERROR_VARIABLE errors
    RESULT_VARIABLE result)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "${tool} failed on ${SCADA_FILE}: ${errors}")
  endif()
  string(APPEND symbols "${read_output}")
endmacro()

set(symbols "")
if(SCADA_UNDEFINED_TOO)
  # The symbol table, empty for a stripped program; the dynamic symbols,
  # which stripping keeps; and, with SCADA_READELF, the libraries the
  # program needs (a shared runtime is one of them). Every read must work,
  # and together they must give something to check.
  scada_read_binary("${SCADA_NM}" -C)
  scada_read_binary("${SCADA_NM}" -C -D)
  if(SCADA_READELF)
    scada_read_binary("${SCADA_READELF}" -d)
  endif()
else()
  scada_read_binary("${SCADA_NM}" -C --defined-only)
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
  # One line each, which CMake does not wrap, for a test that expects a
  # finding (PASS_REGULAR_EXPRESSION).
  foreach(text IN LISTS found)
    message(STATUS "forbidden: ${text}")
  endforeach()
  list(JOIN found ", " names)
  message(FATAL_ERROR "${SCADA_FILE} defines forbidden symbols: ${names}")
endif()
message(STATUS "${SCADA_FILE}: none of ${SCADA_FORBIDDEN}")
