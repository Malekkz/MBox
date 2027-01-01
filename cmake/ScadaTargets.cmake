# Helpers that create targets following the library-plus-thin-executable
# pattern (CLAUDE.md, How work is organised).

include(ScadaCompileOptions)
include(ScadaInstall)
include(ScadaTestTimeout)

# scada_add_library(<name> SOURCES <files...> [DEPENDS <targets...>])
#
# Creates the static library lib<name>.a as target `lib<name>` with the alias
# `scada::<name without the scada- prefix>`. Public headers are expected in
# `include/` next to the calling CMakeLists.txt.
#
# The target is called `lib<name>` because a service executable usually has
# the same name as its library, and target names must be unique.
function(scada_add_library name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "" "SOURCES;DEPENDS")
  if(arg_UNPARSED_ARGUMENTS OR NOT arg_SOURCES)
    message(FATAL_ERROR "scada_add_library(${name}): bad arguments")
  endif()

  set(target "lib${name}")
  add_library(${target} STATIC ${arg_SOURCES})
  set_target_properties(${target} PROPERTIES OUTPUT_NAME "${name}")
  target_include_directories(${target} PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
  target_link_libraries(${target} PUBLIC ${arg_DEPENDS})
  scada_target_defaults(${target})

  string(REGEX REPLACE "^scada-" "" alias "${name}")
  add_library("scada::${alias}" ALIAS ${target})
endfunction()

# scada_add_executable(<name> SOURCES <files...> [DEPENDS <targets...>]
#                      [DESTINATION <dir>])
#
# Creates an executable and installs it to the binary directory of the staged
# tree (ScadaInstall.cmake), or to DESTINATION, a directory of that tree
# such as SCADA_INSTALL_LIBEXECDIR for a program only another one runs.
function(scada_add_executable name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "DESTINATION" "SOURCES;DEPENDS")
  if(arg_UNPARSED_ARGUMENTS OR NOT arg_SOURCES)
    message(FATAL_ERROR "scada_add_executable(${name}): bad arguments")
  endif()
  if(NOT arg_DESTINATION)
    set(arg_DESTINATION "${SCADA_INSTALL_BINDIR}")
  endif()

  add_executable(${name} ${arg_SOURCES})
  target_link_libraries(${name} PRIVATE ${arg_DEPENDS})
  scada_target_defaults(${name})
  install(TARGETS ${name} RUNTIME DESTINATION "${arg_DESTINATION}")
endfunction()

# The perf tests run in this many shares, one CI job each per architecture
# (decision D-270; three since D-303). Every perf test carries exactly one label
# `perf-share-<n>`, 1 to SCADA_PERF_SHARES, and the target
# `scada-perf-share-<n>` builds what the tests of share n run.
set(SCADA_PERF_SHARES 3)
set(SCADA_PERF_DEFAULT_SHARE 2)

# What googletest prints when its filter selects no test case (#426): a
# test that runs one case by its name fails on it, so that a renamed case
# cannot leave it passing with nothing run.
set(SCADA_NO_TEST_RUN "Running 0 tests")

# scada_perf_share(SHARE <n> TARGETS <targets...> TESTS <tests...>
#                  [ROOT_TESTS <tests...>])
#
# Puts the tests, which carry the label `perf` and were registered by hand,
# in perf share <n>: adds its label to them and the targets they run to
# what `scada-perf-share-<n>` builds. ROOT_TESTS names those of them that
# must run as root: it does not label them `perf-root` (their registration
# does), so that `tools/check/perf_shares.py` can fail a share whose
# `perf-root` tests are not exactly these (#108, D-340).
function(scada_perf_share)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "SHARE" "TARGETS;TESTS;ROOT_TESTS")
  if(arg_UNPARSED_ARGUMENTS OR NOT arg_SHARE OR NOT arg_TESTS
     OR arg_SHARE LESS 1 OR arg_SHARE GREATER SCADA_PERF_SHARES)
    message(FATAL_ERROR "scada_perf_share: bad arguments")
  endif()
  set_property(TEST ${arg_TESTS} APPEND PROPERTY LABELS
    perf-share-${arg_SHARE})
  set_property(GLOBAL APPEND PROPERTY SCADA_PERF_SHARE_${arg_SHARE}_TARGETS
    ${arg_TARGETS})
  set_property(GLOBAL APPEND PROPERTY SCADA_PERF_SHARE_${arg_SHARE}_ROOT
    ${arg_ROOT_TESTS})
endfunction()

# scada_perf_share_targets()
#
# Called once, after every directory: the targets `scada-perf-share-<n>`,
# and `perf-root-tests.json` in the build directory, each share's
# ROOT_TESTS, for `tools/check/perf_shares.py`.
# A share can be empty in a build that leaves its tests out (the sanitizer
# builds); in the `perf` build, `tools/check/perf_shares.py verify` fails a
# share that selects no test.
function(scada_perf_share_targets)
  set(root_json "{")
  foreach(share RANGE 1 ${SCADA_PERF_SHARES})
    get_property(root GLOBAL PROPERTY SCADA_PERF_SHARE_${share}_ROOT)
    set(names "")
    foreach(test IN LISTS root)
      if(names)
        string(APPEND names ", ")
      endif()
      string(APPEND names "\"${test}\"")
    endforeach()
    if(share GREATER 1)
      string(APPEND root_json ", ")
    endif()
    string(APPEND root_json "\"${share}\": [${names}]")
  endforeach()
  string(APPEND root_json "}\n")
  file(WRITE "${PROJECT_BINARY_DIR}/perf-root-tests.json" "${root_json}")
  foreach(share RANGE 1 ${SCADA_PERF_SHARES})
    add_custom_target(scada-perf-share-${share})
    get_property(targets GLOBAL PROPERTY SCADA_PERF_SHARE_${share}_TARGETS)
    if(targets)
      list(REMOVE_DUPLICATES targets)
      add_dependencies(scada-perf-share-${share} ${targets})
    endif()
  endforeach()
endfunction()

# scada_add_test(<name> KIND <unit|integration|perf> SOURCES <files...>
#                [DEPENDS <targets...>] [ENVIRONMENT <NAME=value...>]
#                [SUITES <suite...> [OTHERS_FIRST <suite...>]]
#                [SHARES <part> <Suite[:Suite...]> <seconds> ...]
#                [GATES <Suite.Test...>] [EXCLUDE <Suite.Test...>]
#                [PERF_SHARE <n>]
#                [TIMEOUT <seconds>])
#
# Creates a GoogleTest executable and registers it with CTest as one test,
# labelled with its kind. It is not installed. The framework supplies main().
#
# The executable is one CTest test, not one per test case, so that the test
# list does not have to be read out of the binary at build time; that would
# not work for a cross build without an emulator.
#
# SUITES registers instead one CTest test per suite named, `<name>.<suite>`
# running `--gtest_filter=<suite>.*`, and `<name>.others` running every
# suite not named, so that a suite added later is never left out. Each has
# the kind's own limit: for an executable whose suites together take most
# of it (decision D-185, the committee on #233). A named suite that matches
# no test case, after a rename, would run nothing and pass: each named
# suite's test fails when googletest reports "Running 0 tests", as a gate
# does (#496).
#
# OTHERS_FIRST, with SUITES only, splits `<name>.others` in two when the
# suites not named come near the kind's limit together: `<name>.others-first`
# runs the suites listed here, and `<name>.others` every suite in neither
# list, so that each test case still runs in exactly one CTest test and a
# suite added later lands in `<name>.others` (#496). A listed suite that
# matches no test case runs in neither and is not missed; the first part
# fails when googletest reports "Running 0 tests", as a named suite does.
#
# SHARES splits an executable into parts of several suites each, for one
# that comes near its kind's limit as a whole (#676, D-413): each triple
# registers `<name>.<part>` running `--gtest_filter=<Suite>.*:...` with a
# limit of <seconds>, which may never exceed the kind's (scada_test_timeout),
# and `<name>.others` runs every suite in no part, under TIMEOUT, so that a
# suite added later is never left out. A part that matches no test case,
# after a rename, fails when googletest reports "Running 0 tests". EXCLUDE
# names filter patterns (`Suite.*`) that `<name>.others` leaves out because
# other tests run them. The test `<name>.shares` checks that the CTest tests
# running this executable select every test case exactly once, and that
# every suite a part names still matches a test case
# (gtest_shares_check.cmake). SUITES, SHARES and GATES do not go together.
#
# GATES does the same for single test cases: `<name>.<Suite.Test>` running
# `--gtest_filter=<Suite.Test>`, and `<name>.others` running every test not
# named, for an executable whose test cases each take long enough that a
# whole suite would come near the kind's limit (#426). EXCLUDE names test
# cases `<name>.others` leaves out because they are registered elsewhere
# (with another environment, say).
# A gate that matches no test case, after a rename, would run nothing and
# pass: each gate test fails when googletest reports "Running 0 tests"
# (SCADA_NO_TEST_RUN; FAIL_REGULAR_EXPRESSION keeps the exit status's
# verdict too). A gate is one exact name: a pattern (`*`, `?`, `-`, `:`)
# is refused at configure time.
#
# TIMEOUT lowers the kind's CTest limit (60 s unit, 300 s integration,
# 600 s perf) for every test the call registers; it may never raise it
# (scada_test_timeout, decision D-270, #505).
#
# PERF_SHARE, for KIND perf only, puts the test in that perf share
# (SCADA_PERF_DEFAULT_SHARE if not given; decision D-270). Targets the test
# runs besides its own executable (add_dependencies of the caller) are built
# with it, as `scada-perf-share-<n>` depends on the executable.
function(scada_add_test name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "KIND;PERF_SHARE;TIMEOUT"
    "SOURCES;DEPENDS;ENVIRONMENT;SUITES;SHARES;GATES;EXCLUDE;OTHERS_FIRST")
  set(splits 0)
  foreach(split IN ITEMS arg_SUITES arg_SHARES arg_GATES)
    if(${split})
      math(EXPR splits "${splits} + 1")
    endif()
  endforeach()
  if(arg_UNPARSED_ARGUMENTS OR NOT arg_SOURCES OR splits GREATER 1
     OR (arg_EXCLUDE AND NOT arg_GATES AND NOT arg_SHARES)
     OR (arg_OTHERS_FIRST AND NOT arg_SUITES))
    message(FATAL_ERROR "scada_add_test(${name}): bad arguments")
  endif()
  if(arg_PERF_SHARE AND NOT arg_KIND STREQUAL "perf")
    message(FATAL_ERROR "scada_add_test(${name}): PERF_SHARE needs KIND perf")
  endif()

  # Seconds. A test that exceeds its limit is a failure, not a slow test.
  scada_test_timeout("${arg_KIND}" "${arg_TIMEOUT}" timeout)

  set(labels ${arg_KIND})
  if(arg_KIND STREQUAL "perf")
    if(NOT arg_PERF_SHARE)
      set(arg_PERF_SHARE ${SCADA_PERF_DEFAULT_SHARE})
    endif()
    if(arg_PERF_SHARE LESS 1 OR arg_PERF_SHARE GREATER SCADA_PERF_SHARES)
      message(FATAL_ERROR "scada_add_test(${name}): no perf share ${arg_PERF_SHARE}")
    endif()
    list(APPEND labels perf-share-${arg_PERF_SHARE})
    set_property(GLOBAL APPEND PROPERTY
      SCADA_PERF_SHARE_${arg_PERF_SHARE}_TARGETS ${name})
  endif()

  add_executable(${name} ${arg_SOURCES})
  target_link_libraries(${name} PRIVATE ${arg_DEPENDS} GTest::gtest_main)
  scada_target_defaults(${name})
  if(arg_GATES)
    set(named "")
    foreach(gate IN LISTS arg_GATES)
      if(gate MATCHES "[*?:-]")
        message(FATAL_ERROR
          "scada_add_test(${name}): GATES entry ${gate} is a pattern")
      endif()
      add_test(NAME ${name}.${gate} COMMAND ${name} --gtest_filter=${gate})
      set_tests_properties(${name}.${gate} PROPERTIES
        LABELS "${labels}"
        TIMEOUT ${timeout}
        FAIL_REGULAR_EXPRESSION "${SCADA_NO_TEST_RUN}"
        ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};${arg_ENVIRONMENT}")
      list(APPEND named "${gate}")
    endforeach()
    list(APPEND named ${arg_EXCLUDE})
    list(JOIN named ":" excluded)
    add_test(NAME ${name}.others COMMAND ${name} --gtest_filter=-${excluded})
    set_tests_properties(${name}.others PROPERTIES
      LABELS "${labels}"
      TIMEOUT ${timeout}
      ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};${arg_ENVIRONMENT}")
    return()
  endif()
  if(arg_SHARES)
    list(LENGTH arg_SHARES count)
    math(EXPR remainder "${count} % 3")
    if(count EQUAL 0 OR NOT remainder EQUAL 0)
      message(FATAL_ERROR
        "scada_add_test(${name}): SHARES takes <part> <suites> <seconds> triples")
    endif()
    set(named "")
    math(EXPR last "${count} - 1")
    foreach(index RANGE 0 ${last} 3)
      math(EXPR at_suites "${index} + 1")
      math(EXPR at_seconds "${index} + 2")
      list(GET arg_SHARES ${index} part)
      list(GET arg_SHARES ${at_suites} suites)
      list(GET arg_SHARES ${at_seconds} seconds)
      if(NOT part MATCHES "^[a-z0-9-]+$" OR part STREQUAL "others"
         OR part STREQUAL "shares")
        message(FATAL_ERROR "scada_add_test(${name}): bad SHARES part '${part}'")
      endif()
      string(REPLACE ":" ";" suites "${suites}")
      set(filter "")
      foreach(suite IN LISTS suites)
        if(NOT suite MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
          message(FATAL_ERROR
            "scada_add_test(${name}): SHARES suite '${suite}' is not a suite name")
        endif()
        list(APPEND filter "${suite}.*")
      endforeach()
      list(APPEND named ${filter})
      list(JOIN filter ":" filter)
      scada_test_timeout("${arg_KIND}" "${seconds}" part_timeout)
      add_test(NAME ${name}.${part} COMMAND ${name} --gtest_filter=${filter})
      set_tests_properties(${name}.${part} PROPERTIES
        LABELS "${labels}"
        TIMEOUT ${part_timeout}
        FAIL_REGULAR_EXPRESSION "${SCADA_NO_TEST_RUN}"
        ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};${arg_ENVIRONMENT}")
    endforeach()
    list(APPEND named ${arg_EXCLUDE})
    list(JOIN named ":" excluded)
    add_test(NAME ${name}.others COMMAND ${name} --gtest_filter=-${excluded})
    set_tests_properties(${name}.others PROPERTIES
      LABELS "${labels}"
      TIMEOUT ${timeout}
      ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};${arg_ENVIRONMENT}")
    # The check reads the tests CTest registered, so it runs after every
    # other directory has added its own; its label is the executable's.
    add_test(NAME ${name}.shares
      COMMAND ${CMAKE_COMMAND} "-DCTEST=${CMAKE_CTEST_COMMAND}"
        "-DBUILD_DIR=${PROJECT_BINARY_DIR}"
        "-DPROGRAM=$<TARGET_FILE:${name}>"
        -P "${PROJECT_SOURCE_DIR}/cmake/gtest_shares_check.cmake")
    set_tests_properties(${name}.shares PROPERTIES
      LABELS "${labels}"
      TIMEOUT 60
      ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};${arg_ENVIRONMENT}")
    return()
  endif()
  if(NOT arg_SUITES)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
      LABELS "${labels}"
      TIMEOUT ${timeout}
      ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};${arg_ENVIRONMENT}")
    return()
  endif()
  set(named "")
  foreach(suite IN LISTS arg_SUITES)
    add_test(NAME ${name}.${suite}
      COMMAND ${name} --gtest_filter=${suite}.*)
    set_tests_properties(${name}.${suite} PROPERTIES
      LABELS "${labels}"
      TIMEOUT ${timeout}
      FAIL_REGULAR_EXPRESSION "${SCADA_NO_TEST_RUN}"
      ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};${arg_ENVIRONMENT}")
    list(APPEND named "${suite}.*")
  endforeach()
  if(arg_OTHERS_FIRST)
    set(first "")
    foreach(suite IN LISTS arg_OTHERS_FIRST)
      if(suite MATCHES "[*?:.-]" OR suite IN_LIST arg_SUITES)
        message(FATAL_ERROR
          "scada_add_test(${name}): OTHERS_FIRST entry ${suite} is a pattern or a named suite")
      endif()
      list(APPEND first "${suite}.*")
    endforeach()
    list(JOIN first ":" first_filter)
    add_test(NAME ${name}.others-first
      COMMAND ${name} --gtest_filter=${first_filter})
    set_tests_properties(${name}.others-first PROPERTIES
      LABELS "${labels}"
      TIMEOUT ${timeout}
      FAIL_REGULAR_EXPRESSION "${SCADA_NO_TEST_RUN}"
      ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};${arg_ENVIRONMENT}")
    list(APPEND named ${first})
  endif()
  list(JOIN named ":" excluded)
  add_test(NAME ${name}.others COMMAND ${name} --gtest_filter=-${excluded})
  set_tests_properties(${name}.others PROPERTIES
    LABELS "${labels}"
    TIMEOUT ${timeout}
    ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};${arg_ENVIRONMENT}")
endfunction()

# scada_add_fuzz_target(<name> SOURCES <files...> [DEPENDS <targets...>]
#                       [EXPECT_FINDING <regex>])
#
# Creates a fuzz target: an executable whose sources define
# LLVMFuzzerTestOneInput. The seed corpus is the directory `corpus/<name>/`
# next to the calling CMakeLists.txt and must exist.
#
# With SCADA_SANITIZER=fuzz the target is linked with libFuzzer and the test
# `<name>` (label `fuzz`) runs it for SCADA_FUZZ_SECONDS; any crash, sanitizer
# report or input that takes longer than 10 s fails it. In every other build
# the target is linked with a driver that replays the seed corpus once, as the
# unit test `<name>-corpus`, so that the corpus is also a regression test on
# both architectures and under the other sanitizers.
#
# EXPECT_FINDING inverts the fuzz run: the test passes only if the fuzzer
# stops with a report matching <regex> within the time. It exists for the
# sample that proves fuzzing works, not for product code.
#
# DICTIONARY <file>, a path relative to the calling CMakeLists.txt, gives
# the fuzz run a libFuzzer dictionary (`-dict=`): words of the input's
# format that random mutation rarely finds, such as key names.
function(scada_add_fuzz_target name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "EXPECT_FINDING;DICTIONARY"
    "SOURCES;DEPENDS")
  if(arg_UNPARSED_ARGUMENTS OR NOT arg_SOURCES)
    message(FATAL_ERROR "scada_add_fuzz_target(${name}): bad arguments")
  endif()
  set(seed_corpus "${CMAKE_CURRENT_SOURCE_DIR}/corpus/${name}")
  if(NOT IS_DIRECTORY "${seed_corpus}")
    message(FATAL_ERROR
      "scada_add_fuzz_target(${name}): no seed corpus at ${seed_corpus}")
  endif()
  if(arg_DICTIONARY)
    set(dictionary "${CMAKE_CURRENT_SOURCE_DIR}/${arg_DICTIONARY}")
    if(NOT EXISTS "${dictionary}")
      message(FATAL_ERROR
        "scada_add_fuzz_target(${name}): no dictionary at ${dictionary}")
    endif()
  endif()

  add_executable(${name} ${arg_SOURCES})
  target_link_libraries(${name} PRIVATE ${arg_DEPENDS})
  scada_target_defaults(${name})
  set_property(GLOBAL APPEND PROPERTY SCADA_FUZZ_TARGETS ${name})

  if(NOT SCADA_SANITIZER STREQUAL "fuzz")
    target_link_libraries(${name} PRIVATE scada::fuzz-replay)
    add_test(NAME ${name}-corpus COMMAND ${name} "${seed_corpus}")
    set_tests_properties(${name}-corpus PROPERTIES
      LABELS unit
      TIMEOUT 60
      ENVIRONMENT "${SCADA_TEST_ENVIRONMENT}")
    return()
  endif()

  target_link_options(${name} PRIVATE -fsanitize=fuzzer)

  # Inputs the fuzzer discovers and the inputs that made it fail go to the
  # build tree; the seed corpus in the source tree is only read.
  set(work_dir "${CMAKE_CURRENT_BINARY_DIR}/${name}-work")
  set(found_corpus "${work_dir}/corpus")
  set(artifacts "${work_dir}/artifacts")
  file(MAKE_DIRECTORY "${found_corpus}" "${artifacts}")
  set(fuzz_command
    "$<TARGET_FILE:${name}>"
    "-max_total_time=${SCADA_FUZZ_SECONDS}"
    "-timeout=10"
    "-artifact_prefix=${artifacts}/")
  if(arg_DICTIONARY)
    list(APPEND fuzz_command "-dict=${dictionary}")
  endif()
  list(APPEND fuzz_command "${found_corpus}" "${seed_corpus}")

  if(arg_EXPECT_FINDING)
    # Start from the seed corpus alone each time, so that the result does not
    # depend on what an earlier run left behind.
    list(JOIN fuzz_command "|" joined_command)
    add_test(NAME ${name} COMMAND "${CMAKE_COMMAND}"
      "-DSCADA_COMMAND=${joined_command}"
      "-DSCADA_REGEX=${arg_EXPECT_FINDING}"
      "-DSCADA_FRESH_DIRS=${found_corpus}|${artifacts}"
      -P "${PROJECT_SOURCE_DIR}/cmake/ExpectFinding.cmake")
  else()
    add_test(NAME ${name} COMMAND ${fuzz_command})
  endif()
  math(EXPR timeout "${SCADA_FUZZ_SECONDS} + 60")
  # REQUIRED_FILES names the executable, so that
  # `tools/check/fuzz_targets.py verify` can tell, before the run, that the
  # fuzz build made it (D-280).
  set_tests_properties(${name} PROPERTIES
    LABELS fuzz
    TIMEOUT ${timeout}
    REQUIRED_FILES "$<TARGET_FILE:${name}>"
    ENVIRONMENT "${SCADA_TEST_ENVIRONMENT}")
endfunction()

# scada_fuzz_targets()
#
# Called once, after every directory: the target `scada-fuzz-targets`, which
# builds every fuzz target and what they link, and nothing else. The `fuzz`
# build preset builds only it (D-280): the fuzz build runs no other test.
function(scada_fuzz_targets)
  add_custom_target(scada-fuzz-targets)
  get_property(targets GLOBAL PROPERTY SCADA_FUZZ_TARGETS)
  if(targets)
    add_dependencies(scada-fuzz-targets ${targets})
  endif()
endfunction()
