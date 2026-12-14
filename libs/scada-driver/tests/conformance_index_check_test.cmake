# Tests conformance_index_check.cmake on small indexes written here (#387):
# a value-parameterised test named as GoogleTest names it,
# `Prefix/Suite.Name`, is checked, not taken for a path. Run as a CTest
# test:
#
#   cmake -DCHECKER=<conformance_index_check.cmake> -DWORK_DIR=<directory>
#         -P conformance_index_check_test.cmake
#
# Each case writes a contract with one test in section 15, a source with a
# TEST_P and its instantiation, a TEST_F, and an index whose one row names
# the case's tests; then runs the checker and compares its result and its
# message with what the case expects. Each refused case names `Plain.Runs`
# too, as a real row names other tests: before #387 the checker took a
# name with a slash for a path and passed such a row.

cmake_minimum_required(VERSION 3.21)

foreach(variable CHECKER WORK_DIR)
  if(NOT DEFINED ${variable})
    message(FATAL_ERROR "${variable} is not set")
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}/libs/fixture")
file(WRITE "${WORK_DIR}/contract.md"
  "# Contract\n\n## 15. Conformance tests\n\n1. A test.\n\n## 16. After\n")
file(WRITE "${WORK_DIR}/libs/fixture/fixture_test.cpp"
  "TEST_P(Gateway, Reads) {}\n"
  "TEST_P(Gateway, Writes) {}\n"
  "INSTANTIATE_TEST_SUITE_P(OfTwo, Gateway, ::testing::Values(1, 2));\n"
  "TEST_F(Plain, Runs) {}\n")

set(failures "")

# Runs the checker on an index whose one row names `tests`. `expect` is PASS
# or FAIL; with FAIL, `pattern` must be in the checker's message.
function(check_case label tests expect pattern)
  set(index "${WORK_DIR}/${label}.md")
  file(WRITE "${index}" "| Test | Status | Tests | Notes |\n"
    "| --- | --- | --- | --- |\n"
    "| 1 | covered | ${tests} | |\n")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" "-DCONTRACT=${WORK_DIR}/contract.md"
      "-DINDEX=${index}" "-DSOURCE_DIR=${WORK_DIR}" -P "${CHECKER}"
    RESULT_VARIABLE result
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err)
  # CMake wraps a long message across lines: compared as one line.
  string(REGEX REPLACE "[ \t\r\n]+" " " text "${out}${err}")
  if(expect STREQUAL "PASS" AND NOT result EQUAL 0)
    set(failures "${failures}\n  ${label}: refused, expected to pass:\n${text}"
      PARENT_SCOPE)
  elseif(expect STREQUAL "FAIL" AND result EQUAL 0)
    set(failures "${failures}\n  ${label}: passed, expected to be refused"
      PARENT_SCOPE)
  elseif(expect STREQUAL "FAIL" AND NOT text MATCHES "${pattern}")
    set(failures
      "${failures}\n  ${label}: refused without `${pattern}`:\n${text}"
      PARENT_SCOPE)
  endif()
endfunction()

# What exists passes: every test, a prefix of the suite, and a path, which
# is text.
check_case(existing
  "`OfTwo/Gateway.Reads/*`, `OfTwo/Gateway.Writes`, `OfTwo/Gateway.*`, `Plain.Runs`, `libs/fixture/fixture_test.cpp`"
  PASS "")
# The case of the issue: an instantiation that does not exist.
check_case(no_instantiation "`Plain.Runs`, `Missing/Gateway.Reads/*`" FAIL
  "no instantiation Missing of Gateway")
# A TEST_P that does not exist, in an instantiation that does.
check_case(no_test_p "`Plain.Runs`, `OfTwo/Gateway.Deletes/*`" FAIL
  "no value-parameterised GoogleTest test \\(TEST_P\\) Gateway.Deletes")
# A TEST_F is no value-parameterised test, whatever is instantiated.
check_case(test_f "`Plain.Runs`, `OfTwo/Plain.Runs`" FAIL
  "no instantiation OfTwo of Plain")
# One parameter: the sources cannot say how many there are.
check_case(one_parameter "`Plain.Runs`, `OfTwo/Gateway.Reads/0`" FAIL
  "names one parameter")

if(failures)
  message(FATAL_ERROR "conformance_index_check.cmake:${failures}")
endif()
message(STATUS "conformance_index_check.cmake: 5 cases as expected")
