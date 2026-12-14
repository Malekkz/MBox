# cmake -DSCADA_PROGRAM=<test binary> -DSCADA_NAMES=<Suite.Test|...>
#       [-DSCADA_EMULATOR=<command|args...>] -P GtestNames.cmake
#
# Fails if <test binary> does not have every named test case. A CTest test
# that runs one case by its name (`--gtest_filter=<Suite.Test>`) runs no
# test at all, and passes, once the case is renamed; this googletest has no
# working flag that fails a run of no test (#426). So each name a test
# filters on, or leaves out of `.others`, is looked up here first.
cmake_minimum_required(VERSION 3.21)
foreach(variable SCADA_PROGRAM SCADA_NAMES)
  if(NOT ${variable})
    message(FATAL_ERROR "GtestNames.cmake: ${variable} is not set")
  endif()
endforeach()
set(command "")
if(SCADA_EMULATOR)
  string(REPLACE "|" ";" command "${SCADA_EMULATOR}")
endif()
list(APPEND command "${SCADA_PROGRAM}" --gtest_list_tests)
execute_process(
  COMMAND ${command}
  OUTPUT_VARIABLE listing
  ERROR_VARIABLE errors
  RESULT_VARIABLE result)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "${SCADA_PROGRAM} --gtest_list_tests failed: ${errors}")
endif()

# `Suite.` at the start of a line, then `  Test` for each of its cases; a
# typed or value-parameterised case carries a `  # ...` comment after it.
string(REPLACE "\n" ";" lines "${listing}")
set(known "")
set(suite "")
foreach(line IN LISTS lines)
  if(line MATCHES "^([A-Za-z0-9_/]+\\.)")
    set(suite "${CMAKE_MATCH_1}")
  elseif(line MATCHES "^  ([A-Za-z0-9_/]+)" AND NOT suite STREQUAL "")
    list(APPEND known "${suite}${CMAKE_MATCH_1}")
  endif()
endforeach()
if(NOT known)
  message(FATAL_ERROR "${SCADA_PROGRAM} lists no test: nothing was checked")
endif()

string(REPLACE "|" ";" names "${SCADA_NAMES}")
set(missing "")
foreach(name IN LISTS names)
  if(NOT name IN_LIST known)
    list(APPEND missing "${name}")
  endif()
endforeach()
if(missing)
  list(JOIN missing ", " text)
  message(FATAL_ERROR "${SCADA_PROGRAM} has no test case named: ${text}")
endif()
list(LENGTH names count)
message(STATUS "${SCADA_PROGRAM}: all ${count} named test cases exist")
