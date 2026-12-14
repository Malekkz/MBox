# Checks a driver's conformance index (libs/scada-driver/conformance.md,
# libs/scada-drv-modbus/conformance.md) against section 15 of the driver
# interface contract and the sources (D-231, D-236). Run as a CTest test:
#
#   cmake -DCONTRACT=<contract> -DINDEX=<index> -DSOURCE_DIR=<source dir>
#         [-DINDEX_NAME=<name>] -P conformance_index_check.cmake
#
# INDEX_NAME names the index in the closing line (default `driver`).
#
# Fails, naming each problem, when
# - section 15 of the contract does not number its tests 1, 2, 3, ...,
# - a test of section 15 has no row in the index, or two rows,
# - the index has a row for a test the contract does not have,
# - a row's status is not `covered`, `partial` or `elsewhere`,
# - a `covered` or `partial` row names no test, a `partial` row names no
#   gap, or an `elsewhere` row names neither an issue (`#<number>`) nor a
#   phase (`phase <number>`),
# - a test the row names is no GoogleTest test (TEST, TEST_F or TEST_P in a
#   .cpp file), or a `fuzz:<name>` is no fuzz target
#   (scada_add_fuzz_target in a CMakeLists.txt),
# - a value-parameterised name `Prefix/Suite.Name/*` has no
#   INSTANTIATE_TEST_SUITE_P(Prefix, Suite, ...) or no TEST_P(Suite, Name)
#   (a TEST or TEST_F of that name does not count), names one parameter
#   (`.../<n>`), which the sources cannot confirm, or names none
#   (`Prefix/Suite.Name`), which no test is called (#387).
#
# The names checked are those in backticks in the Tests column that have a
# test's shape: `Suite.Name`, `Suite.Prefix*` or `Suite.*`; `.Name` or
# `Prefix*` for another test of the suite named before it in the row; and
# GoogleTest's form of a value-parameterised test, `Prefix/Suite.Name`
# followed by nothing, `/*` or `/<n>`, and `Prefix/Suite.*` or
# `Prefix/Suite.Name*`. Other names in backticks (files, programs, symbols)
# are text. A name with a slash is a file, not a test, when it is a file
# under the source directory or ends in a file extension (`.cpp`, `.md`,
# ...: `file_extensions` below); otherwise most paths are not of a test's
# form, as they hold a character no identifier holds or more than two
# slashes.

cmake_minimum_required(VERSION 3.21)

foreach(variable CONTRACT INDEX SOURCE_DIR)
  if(NOT DEFINED ${variable})
    message(FATAL_ERROR "${variable} is not set")
  endif()
endforeach()

set(problems "")
macro(problem text)
  list(APPEND problems "${text}")
endmacro()

# The tests of section 15: the numbered items between its heading and the
# next section.
file(READ "${CONTRACT}" contract)
string(FIND "${contract}" "\n## 15. Conformance tests" start)
string(FIND "${contract}" "\n## 16." end)
if(start EQUAL -1 OR end EQUAL -1 OR end LESS start)
  message(FATAL_ERROR "${CONTRACT}: no section 15 followed by section 16")
endif()
math(EXPR length "${end} - ${start}")
string(SUBSTRING "${contract}" ${start} ${length} section)
string(REGEX MATCHALL "\n[0-9]+\\. " items "${section}")
set(count 0)
foreach(item IN LISTS items)
  string(REGEX REPLACE "[^0-9]" "" number "${item}")
  math(EXPR count "${count} + 1")
  if(NOT number EQUAL count)
    problem("contract section 15: test ${number} where ${count} was expected")
  endif()
endforeach()
if(count EQUAL 0)
  message(FATAL_ERROR "${CONTRACT}: section 15 numbers no tests")
endif()

# Every fuzz target of the sources.
file(GLOB_RECURSE listfiles "${SOURCE_DIR}/libs/CMakeLists.txt"
  "${SOURCE_DIR}/services/CMakeLists.txt")
set(fuzzers "")
foreach(listfile IN LISTS listfiles)
  file(READ "${listfile}" text)
  string(REGEX MATCHALL "scada_add_fuzz_target\\([ \t\r\n]*[A-Za-z0-9_]+"
    found "${text}")
  foreach(match IN LISTS found)
    string(REGEX REPLACE "^.*[( \t\r\n]" "" match "${match}")
    list(APPEND fuzzers "${match}")
  endforeach()
endforeach()

# Every GoogleTest test of the sources, as `Suite.Name`; the
# value-parameterised ones (TEST_P) also in `ptests`, and every
# instantiation of a value-parameterised suite as `Prefix/Suite` in
# `instantiations`.
file(GLOB_RECURSE sources
  "${SOURCE_DIR}/libs/*.cpp" "${SOURCE_DIR}/services/*.cpp"
  "${SOURCE_DIR}/tests/*.cpp")
set(gtests "")
set(ptests "")
set(instantiations "")
foreach(source IN LISTS sources)
  file(READ "${source}" text)
  string(REGEX MATCHALL
    "TEST_P\\([ \t\r\n]*[A-Za-z0-9_]+[ \t\r\n]*,[ \t\r\n]*[A-Za-z0-9_]+"
    found "${text}")
  foreach(match IN LISTS found)
    string(REGEX REPLACE "^TEST_P\\(" "" match "${match}")
    string(REGEX REPLACE "[ \t\r\n]" "" match "${match}")
    string(REPLACE "," "." match "${match}")
    list(APPEND ptests "${match}")
  endforeach()
  string(REGEX MATCHALL
    "INSTANTIATE_TEST_SUITE_P\\([ \t\r\n]*[A-Za-z0-9_]+[ \t\r\n]*,[ \t\r\n]*[A-Za-z0-9_]+"
    found "${text}")
  foreach(match IN LISTS found)
    string(REGEX REPLACE "^INSTANTIATE_TEST_SUITE_P\\(" "" match "${match}")
    string(REGEX REPLACE "[ \t\r\n]" "" match "${match}")
    string(REPLACE "," "/" match "${match}")
    list(APPEND instantiations "${match}")
  endforeach()
  string(REGEX MATCHALL
    "TEST(_F|_P)?\\([ \t\r\n]*[A-Za-z0-9_]+[ \t\r\n]*,[ \t\r\n]*[A-Za-z0-9_]+"
    found "${text}")
  foreach(match IN LISTS found)
    string(REGEX REPLACE "^TEST(_F|_P)?\\(" "" match "${match}")
    string(REGEX REPLACE "[ \t\r\n]" "" match "${match}")
    string(REPLACE "," "." match "${match}")
    list(APPEND gtests "${match}")
  endforeach()
endforeach()

# The extensions that make a name with a slash a file even when it is not
# in the sources (`tests/Fixture.cpp`, `docs/README.md`).
set(file_extensions "c|cc|cpp|cxx|h|hh|hpp|cmake|txt|md|json|py|sh|yaml|yml|toml|conf|service|in")

# True in `out` when a test of `tests` (gtests by default) is `name`, or
# starts with `name` before its `*`.
function(test_exists name out)
  set(tests "${gtests}")
  if(ARGC GREATER 2)
    set(tests "${ARGV2}")
  endif()
  if(name MATCHES "^(.*)\\*$")
    string(LENGTH "${CMAKE_MATCH_1}" prefix_length)
    foreach(test IN LISTS tests)
      string(SUBSTRING "${test}" 0 ${prefix_length} head)
      if(head STREQUAL CMAKE_MATCH_1)
        set(${out} TRUE PARENT_SCOPE)
        return()
      endif()
    endforeach()
    set(${out} FALSE PARENT_SCOPE)
  elseif(name IN_LIST tests)
    set(${out} TRUE PARENT_SCOPE)
  else()
    set(${out} FALSE PARENT_SCOPE)
  endif()
endfunction()

# The rows of the index: `| <number> | <status> | <tests> | <notes> |`.
file(STRINGS "${INDEX}" rows REGEX "^\\| [0-9]+ \\|")
set(listed_numbers "")
foreach(row IN LISTS rows)
  # The columns, without the outer bars. A bar inside backticks would split
  # a column; the index has none.
  string(REGEX REPLACE "^\\|(.*)\\|[ \t]*$" "\\1" inner "${row}")
  string(REPLACE ";" "," inner "${inner}")
  string(REPLACE "|" ";" columns "${inner}")
  list(LENGTH columns column_count)
  if(NOT column_count EQUAL 4)
    problem("index: a row with ${column_count} columns: ${row}")
    continue()
  endif()
  list(GET columns 0 number)
  list(GET columns 1 status)
  list(GET columns 2 tests)
  list(GET columns 3 notes)
  string(STRIP "${number}" number)
  string(STRIP "${status}" status)
  string(STRIP "${notes}" notes)
  if(number IN_LIST listed_numbers)
    problem("index: test ${number} has two rows")
  endif()
  list(APPEND listed_numbers "${number}")
  if(number LESS 1 OR number GREATER count)
    problem("index: test ${number} is not in contract section 15")
  endif()
  if(NOT status MATCHES "^(covered|partial|elsewhere)$")
    problem("index: test ${number}: status `${status}`")
  endif()
  if(status STREQUAL "partial" AND notes STREQUAL "")
    problem("index: test ${number} is partial and names no gap")
  endif()
  if(status STREQUAL "elsewhere" AND
     NOT notes MATCHES "#[0-9]+|[Pp]hase [0-9]+")
    problem("index: test ${number} is elsewhere and names no issue or phase")
  endif()
  string(REGEX MATCHALL "`[^`]+`" names "${tests}")
  set(suite "")
  set(checked 0)
  foreach(name IN LISTS names)
    string(REPLACE "`" "" name "${name}")
    if(name MATCHES "^fuzz:(.+)$")
      math(EXPR checked "${checked} + 1")
      if(NOT CMAKE_MATCH_1 IN_LIST fuzzers)
        problem("index: test ${number}: no fuzz target ${CMAKE_MATCH_1}")
      endif()
      continue()
    elseif(name MATCHES "/" AND (EXISTS "${SOURCE_DIR}/${name}" OR
        name MATCHES "\\.(${file_extensions})$"))
      continue()  # a file of the sources, or a file by its extension
    elseif(name MATCHES
        "^([A-Za-z_][A-Za-z0-9_]*)/([A-Z][A-Za-z0-9_]*)\\.([A-Za-z0-9_]+\\*?|\\*)(/[^/]*)?$")
      # A value-parameterised test as GoogleTest names it: its
      # instantiation and its TEST_P are checked, each on its own.
      set(prefix "${CMAKE_MATCH_1}")
      set(suite "${CMAKE_MATCH_2}")
      set(test "${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
      set(parameter "${CMAKE_MATCH_4}")
      math(EXPR checked "${checked} + 1")
      if(parameter STREQUAL "" AND NOT test MATCHES "\\*$")
        # GoogleTest names every instance `.../<n>`: a bare name runs none.
        string(CONCAT why "index: test ${number}: `${name}` names no "
          "parameter, so no test has that name: name "
          "`${prefix}/${test}/*` instead")
        problem("${why}")
      elseif(NOT parameter STREQUAL "" AND NOT parameter STREQUAL "/*")
        string(CONCAT why "index: test ${number}: `${name}` names one "
          "parameter, which the sources cannot confirm: name "
          "`${prefix}/${test}/*` instead")
        problem("${why}")
      endif()
      if(NOT "${prefix}/${suite}" IN_LIST instantiations)
        string(CONCAT why "index: test ${number}: no instantiation "
          "${prefix} of ${suite} (INSTANTIATE_TEST_SUITE_P) for `${name}`")
        problem("${why}")
      endif()
      test_exists("${test}" found "${ptests}")
      if(NOT found)
        string(CONCAT why "index: test ${number}: no value-parameterised "
          "GoogleTest test (TEST_P) ${test} for `${name}`")
        problem("${why}")
      endif()
      continue()
    elseif(name MATCHES "^([A-Z][A-Za-z0-9_]*)\\.([A-Za-z0-9_]+\\*?|\\*)$")
      set(suite "${CMAKE_MATCH_1}")
    elseif(name MATCHES "^\\.([A-Za-z0-9_]+\\*?)$")
      # One test at a time: CMake's OR evaluates both matches, and the
      # second would clear CMAKE_MATCH_1.
      set(name "${suite}.${CMAKE_MATCH_1}")
    elseif(name MATCHES "^([A-Z][A-Za-z0-9_]*\\*)$")
      set(name "${suite}.${CMAKE_MATCH_1}")
    else()
      continue()  # a file, a program or a symbol
    endif()
    if(name MATCHES "^\\.")
      problem("index: test ${number}: `${name}` follows no suite")
      continue()
    endif()
    math(EXPR checked "${checked} + 1")
    test_exists("${name}" found)
    if(NOT found)
      problem("index: test ${number}: no GoogleTest test ${name}")
    endif()
  endforeach()
  if(status MATCHES "^(covered|partial)$" AND checked EQUAL 0)
    problem("index: test ${number} is ${status} and names no test")
  endif()
endforeach()
foreach(number RANGE 1 ${count})
  if(NOT number IN_LIST listed_numbers)
    problem("index: contract test ${number} has no row")
  endif()
endforeach()

if(problems)
  list(REMOVE_DUPLICATES problems)
  list(JOIN problems "\n  " text)
  message(FATAL_ERROR "${INDEX} does not match:\n  ${text}")
endif()
list(LENGTH gtests gtest_count)
if(NOT DEFINED INDEX_NAME)
  set(INDEX_NAME driver)
endif()
message(STATUS "${INDEX_NAME} conformance index: ${count} tests of section 15 "
  "(${gtest_count} GoogleTest tests looked at)")
