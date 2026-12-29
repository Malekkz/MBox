# Tests gtest_shares_check.cmake on made-up CTest lists (#678, D-413). Run
# as a CTest test:
#
#   cmake -DCHECKER=<gtest_shares_check.cmake> -DFIXTURE=<executable>
#         -DWORK_DIR=<directory> -P gtest_shares_check_test.cmake
#
# FIXTURE has the suites Alpha (two test cases), Beta and Gamma. Each case
# writes the list CTest would give (`ctest --show-only=json-v1`, only the
# fields the checker reads), runs the checker on it with TESTS_JSON, and
# compares its result and its message with what the case expects.

cmake_minimum_required(VERSION 3.21)

foreach(variable CHECKER FIXTURE WORK_DIR)
  if(NOT DEFINED ${variable})
    message(FATAL_ERROR "${variable} is not set")
  endif()
endforeach()
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

# One test of the list: its name, the words before the program (an
# emulator), its arguments, and GTEST_FILTER in its environment, as JSON.
function(test_json out name runner arguments environment)
  set(words "")
  foreach(word IN LISTS runner)
    list(APPEND words "\"${word}\"")
  endforeach()
  list(APPEND words "\"${FIXTURE}\"")
  foreach(word IN LISTS arguments)
    list(APPEND words "\"${word}\"")
  endforeach()
  list(JOIN words ", " words)
  set(properties "")
  if(NOT environment STREQUAL "")
    set(properties
      ", \"properties\": [{\"name\": \"ENVIRONMENT\", \"value\": [\"A=1\", \"${environment}\"]}]")
  endif()
  set(${out} "{\"name\": \"${name}\", \"command\": [${words}]${properties}}"
    PARENT_SCOPE)
endfunction()

# A sound split: Alpha, Beta, and the rest by its environment, as the
# executable's one test was before #676. RUNNER goes before the program.
function(sound_split out runner)
  test_json(alpha "part.alpha" "${runner}" "--gtest_filter=Alpha.*" "")
  test_json(beta "part.beta" "${runner}" "--gtest_filter=Beta.*" "")
  test_json(rest "part.others" "${runner}" "" "GTEST_FILTER=-Alpha.*:Beta.*")
  set(${out} "${alpha}|${beta}|${rest}" PARENT_SCOPE)
endfunction()

set(failures "")

# Runs the checker on the tests (JSON objects joined by `|`) and compares:
# EXPECT is PASS or a regular expression the failure's message must match.
function(check_case case tests expect)
  string(REPLACE "|" ", " tests "${tests}")
  # Words of an unrelated test, which the checker must pass over.
  set(other "{\"name\": \"unrelated\", \"command\": [\"${CMAKE_COMMAND}\", \"-E\", \"true\"]}")
  set(file "${WORK_DIR}/${case}.json")
  file(WRITE "${file}" "{\"kind\": \"ctestInfo\", \"tests\": [${other}, ${tests}]}\n")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" "-DPROGRAM=${FIXTURE}" "-DTESTS_JSON=${file}"
      -P "${CHECKER}"
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    RESULT_VARIABLE status)
  set(text "${out}${err}")
  if(expect STREQUAL "PASS")
    if(NOT status EQUAL 0)
      set(failures "${failures}\n${case}: expected to pass, failed:\n${text}"
        PARENT_SCOPE)
    endif()
  elseif(status EQUAL 0)
    set(failures "${failures}\n${case}: expected to fail (${expect}), passed:\n${text}"
      PARENT_SCOPE)
  elseif(NOT text MATCHES "${expect}")
    set(failures "${failures}\n${case}: failed without '${expect}':\n${text}"
      PARENT_SCOPE)
  endif()
endfunction()

# a. A sound split passes.
sound_split(tests "")
check_case(a-sound "${tests}" PASS)

# b. A part with a suite renamed beside one that still matches: no test
# case is lost (Renamed.* matches nothing and Alpha's are run), but the part
# names a suite that is gone.
test_json(alpha "part.alpha" "" "--gtest_filter=Alpha.*:Renamed.*" "")
test_json(beta "part.beta" "" "--gtest_filter=Beta.*" "")
test_json(rest "part.others" "" "--gtest_filter=-Alpha.*:Renamed.*:Beta.*" "")
check_case(b-stale-suite "${alpha}|${beta}|${rest}"
  "part\\.alpha: Renamed\\.\\* selects no test case")

# c. Under an emulator, which CMake puts before the program: a pass-through
# one, `cmake -E env`. The part whose filter is in its environment has the
# program as its command's last word.
sound_split(tests "${CMAKE_COMMAND};-E;env")
check_case(c-emulator "${tests}" PASS)

# d. A test case in no CTest test.
test_json(alpha "part.alpha" "" "--gtest_filter=Alpha.*" "")
test_json(rest "part.others" "" "--gtest_filter=-Alpha.*:Beta.*" "")
check_case(d-in-none "${alpha}|${rest}" "Beta\\.One is in no CTest test")

# e. A test case in two.
test_json(alpha "part.alpha" "" "--gtest_filter=Alpha.*" "")
test_json(beta "part.beta" "" "--gtest_filter=Beta.*" "")
test_json(rest "part.others" "" "--gtest_filter=-Alpha.*" "")
check_case(e-in-two "${alpha}|${beta}|${rest}"
  "Beta\\.One is in 2 CTest tests: part\\.beta, part\\.others")

# f. A CTest test that selects nothing.
sound_split(tests "")
test_json(none "part.none" "" "--gtest_filter=Nothing.*" "")
check_case(f-selects-none "${tests}|${none}" "part\\.none selects no test case")

if(failures)
  message(FATAL_ERROR "gtest_shares_check_test:${failures}")
endif()
message(STATUS "gtest_shares_check_test: 6 cases as expected")
