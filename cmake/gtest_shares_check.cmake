# gtest_shares_check.cmake: the CTest tests that run one GoogleTest
# executable select each of its test cases exactly once (#676, D-413).
#
#   cmake -DCTEST=<ctest> -DBUILD_DIR=<dir> -DPROGRAM=<executable>
#         -P gtest_shares_check.cmake
#
# It reads the tests CTest has registered (`ctest --show-only=json-v1`),
# not a copy of their filters, takes every test whose command is PROGRAM,
# and lists the test cases each one selects with `--gtest_list_tests` under
# that test's own filter: its `--gtest_filter=` argument, else GTEST_FILTER
# in its environment, else every test case. It fails, with one line per
# fault, when a test case of the executable is in no CTest test, when one is
# in two or more, and when a CTest test selects none.

foreach(variable IN ITEMS CTEST BUILD_DIR PROGRAM)
  if(NOT ${variable})
    message(FATAL_ERROR "gtest_shares_check: ${variable} is not set")
  endif()
endforeach()
file(REAL_PATH "${PROGRAM}" program)

execute_process(
  COMMAND "${CTEST}" --show-only=json-v1
  WORKING_DIRECTORY "${BUILD_DIR}"
  OUTPUT_VARIABLE json
  RESULT_VARIABLE status)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "gtest_shares_check: ctest --show-only failed: ${status}")
endif()

# The test cases one filter selects, as Suite.Test, into `out`.
function(list_cases filter out)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env --unset=GTEST_FILTER
      "${program}" --gtest_list_tests "--gtest_filter=${filter}"
    OUTPUT_VARIABLE listing
    RESULT_VARIABLE status)
  if(NOT status EQUAL 0)
    message(FATAL_ERROR
      "gtest_shares_check: ${program} --gtest_list_tests failed: ${status}")
  endif()
  string(REPLACE ";" "\\;" listing "${listing}")
  string(REPLACE "\n" ";" lines "${listing}")
  set(cases "")
  set(suite "")
  foreach(line IN LISTS lines)
    if(line MATCHES "^([A-Za-z_][A-Za-z0-9_/]*)\\.")
      set(suite "${CMAKE_MATCH_1}")
    elseif(line MATCHES "^  ([A-Za-z_][A-Za-z0-9_/]*)")
      list(APPEND cases "${suite}.${CMAKE_MATCH_1}")
    endif()
  endforeach()
  set(${out} "${cases}" PARENT_SCOPE)
endfunction()

# The tests of this executable, with their filters. Each test's object is
# taken out once, so that the large document is not walked again for each
# of its fields.
string(JSON tests GET "${json}" tests)
string(JSON count LENGTH "${tests}")
set(names "")
math(EXPR last "${count} - 1")
foreach(index RANGE 0 ${last})
  string(JSON test GET "${tests}" ${index})
  string(JSON command ERROR_VARIABLE no_command GET "${test}" command)
  if(no_command)
    continue()
  endif()
  string(JSON first GET "${command}" 0)
  if(NOT EXISTS "${first}")
    continue()
  endif()
  file(REAL_PATH "${first}" first)
  if(NOT first STREQUAL program)
    continue()
  endif()
  string(JSON name GET "${test}" name)
  set(filter "")
  string(JSON arguments LENGTH "${command}")
  math(EXPR last_argument "${arguments} - 1")
  foreach(at RANGE 1 ${last_argument})
    string(JSON argument GET "${command}" ${at})
    if(argument MATCHES "^--gtest_filter=(.*)$")
      set(filter "${CMAKE_MATCH_1}")
    endif()
  endforeach()
  if(filter STREQUAL "")
    string(JSON properties ERROR_VARIABLE no_properties GET "${test}" properties)
    if(NOT no_properties)
      string(JSON property_count LENGTH "${properties}")
      math(EXPR last_property "${property_count} - 1")
      foreach(at RANGE 0 ${last_property})
        string(JSON property_name GET "${properties}" ${at} name)
        if(property_name STREQUAL "ENVIRONMENT")
          string(JSON values GET "${properties}" ${at} value)
          string(JSON value_count LENGTH "${values}")
          math(EXPR last_value "${value_count} - 1")
          foreach(value_at RANGE 0 ${last_value})
            string(JSON value GET "${values}" ${value_at})
            if(value MATCHES "^GTEST_FILTER=(.*)$")
              set(filter "${CMAKE_MATCH_1}")
            endif()
          endforeach()
        endif()
      endforeach()
    endif()
  endif()
  if(filter STREQUAL "")
    set(filter "*")
  endif()
  list(APPEND names "${name}")
  set(filter_of_${name} "${filter}")
endforeach()

set(faults "")
if(NOT names)
  list(APPEND faults "no CTest test runs ${program}")
endif()

list_cases("*" all_cases)
foreach(name IN LISTS names)
  list_cases("${filter_of_${name}}" cases)
  if(NOT cases)
    list(APPEND faults "${name} selects no test case")
  endif()
  foreach(case IN LISTS cases)
    list(APPEND tests_of_${case} "${name}")
  endforeach()
endforeach()

list(LENGTH all_cases case_count)
foreach(case IN LISTS all_cases)
  list(LENGTH tests_of_${case} times)
  if(times EQUAL 0)
    list(APPEND faults "${case} is in no CTest test")
  elseif(times GREATER 1)
    string(REPLACE ";" ", " in "${tests_of_${case}}")
    list(APPEND faults "${case} is in ${times} CTest tests: ${in}")
  endif()
endforeach()

list(LENGTH names test_count)
if(faults)
  string(REPLACE ";" "\n  " text "${faults}")
  message(FATAL_ERROR "gtest_shares_check: ${program}:\n  ${text}")
endif()
message(STATUS "gtest_shares_check: ${case_count} test cases, each in "
  "exactly one of ${test_count} CTest tests: ${names}")
