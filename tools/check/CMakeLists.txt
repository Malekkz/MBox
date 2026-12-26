# The `check` target: formatter, linter, banned-function and SCADA_RT checks
# (docs/coding-standard.md, section 13). See README.md in this directory.
#
# The tools are needed only for this target. A build without them works; the
# `check` target then fails and says what is missing.

find_package(Python3 3.8 COMPONENTS Interpreter)

# clang-format and clang-query are looked for next to clang-tidy first, so
# that all three come from the same LLVM installation.
find_program(SCADA_CLANG_TIDY clang-tidy DOC "Path of clang-tidy")
set(scada_llvm_hint "")
if(SCADA_CLANG_TIDY)
  file(REAL_PATH "${SCADA_CLANG_TIDY}" scada_clang_tidy_real)
  get_filename_component(scada_llvm_hint "${scada_clang_tidy_real}" DIRECTORY)
endif()
find_program(SCADA_CLANG_FORMAT clang-format HINTS ${scada_llvm_hint}
  DOC "Path of clang-format")
find_program(SCADA_CLANG_QUERY clang-query HINTS ${scada_llvm_hint}
  DOC "Path of clang-query")

set(scada_check_missing "")
if(NOT Python3_Interpreter_FOUND)
  list(APPEND scada_check_missing "Python 3.8 or newer")
endif()
foreach(tool IN ITEMS CLANG_FORMAT CLANG_TIDY CLANG_QUERY)
  if(NOT SCADA_${tool})
    string(TOLOWER "${tool}" tool_name)
    string(REPLACE "_" "-" tool_name "${tool_name}")
    list(APPEND scada_check_missing
      "${tool_name} (set SCADA_${tool} to its path)")
  endif()
endforeach()

if(scada_check_missing)
  list(JOIN scada_check_missing ", " scada_check_missing_text)
  message(WARNING
    "The 'check' target and its tests are not available. Not found: "
    "${scada_check_missing_text}.")
  add_custom_target(check
    COMMAND ${CMAKE_COMMAND} -E echo
      "check: cannot run. Not found: ${scada_check_missing_text}."
    COMMAND ${CMAKE_COMMAND} -E false
    VERBATIM)
  return()
endif()

# Empty: clang-tidy lints every translation unit. A revision: it lints only
# the units the changes since its merge base with HEAD could have affected,
# and everything if that cannot be worked out. The pipeline sets it on a pull
# request (docs/decisions.md, D-67). The other checks run on every file
# either way.
set(SCADA_CHECK_TIDY_BASE "" CACHE STRING
  "check: lint only what changed since this revision (empty: everything)")
set(scada_check_tidy_base "")
if(SCADA_CHECK_TIDY_BASE)
  set(scada_check_tidy_base --tidy-base "${SCADA_CHECK_TIDY_BASE}")
endif()

# A revision: the `decisions` check also fails if a file of docs/decisions/
# that the revision has was deleted or renamed (D-352). The pipeline sets it
# to the base of a pull request, or to the commit before a push.
set(SCADA_CHECK_DECISIONS_BASE "" CACHE STRING
  "check: decision files of this revision may not be deleted or renamed (empty: not checked)")
set(scada_check_decisions_base "")
if(SCADA_CHECK_DECISIONS_BASE)
  set(scada_check_decisions_base --decisions-base "${SCADA_CHECK_DECISIONS_BASE}")
endif()

# For the pipeline, which runs the checks in several jobs (D-68). Empty, the
# default: every check, and clang-tidy lints all of its units in one run.
# SCADA_CHECK_ONLY runs only the listed checks (format, tidy, banned, rt,
# decisions).
# SCADA_CHECK_TIDY_SHARE "K/N" lints only share K of N of the units, needs
# SCADA_CHECK_ONLY "tidy", and writes what it linted to
# SCADA_CHECK_TIDY_RECORD if set. SCADA_CHECK_QUERY_SHARE "K/N" runs the
# banned and rt checks on share K of N of the units only, needs
# SCADA_CHECK_ONLY "banned;rt", and writes what it checked to
# SCADA_CHECK_QUERY_RECORD if set (D-303).
set(SCADA_CHECK_ONLY "" CACHE STRING
  "check: run only these checks, a list of format, tidy, banned, rt and decisions (empty: all)")
set(SCADA_CHECK_TIDY_SHARE "" CACHE STRING
  "check: lint only share K/N of the units clang-tidy lints (empty: all)")
set(SCADA_CHECK_TIDY_RECORD "" CACHE FILEPATH
  "check: with SCADA_CHECK_TIDY_SHARE, write what the share linted here")
set(SCADA_CHECK_QUERY_SHARE "" CACHE STRING
  "check: run banned and rt only on share K/N of the units (empty: all)")
set(SCADA_CHECK_QUERY_RECORD "" CACHE FILEPATH
  "check: with SCADA_CHECK_QUERY_SHARE, write what the share checked here")
set(scada_check_split "")
foreach(check IN LISTS SCADA_CHECK_ONLY)
  list(APPEND scada_check_split --only "${check}")
endforeach()
if(SCADA_CHECK_TIDY_SHARE)
  list(APPEND scada_check_split --tidy-share "${SCADA_CHECK_TIDY_SHARE}")
endif()
if(SCADA_CHECK_TIDY_RECORD)
  list(APPEND scada_check_split --tidy-record "${SCADA_CHECK_TIDY_RECORD}")
endif()
if(SCADA_CHECK_QUERY_SHARE)
  list(APPEND scada_check_split --query-share "${SCADA_CHECK_QUERY_SHARE}")
endif()
if(SCADA_CHECK_QUERY_RECORD)
  list(APPEND scada_check_split --query-record "${SCADA_CHECK_QUERY_RECORD}")
endif()

set(scada_check_tools
  --clang-format "${SCADA_CLANG_FORMAT}"
  --clang-tidy "${SCADA_CLANG_TIDY}"
  --clang-query "${SCADA_CLANG_QUERY}")

# The fixtures break the rules on purpose; the tests below cover them. The
# sanitizer fixtures are deliberate bugs too, and exist only in the sanitizer
# builds (tests/sanitizer-fixtures/CMakeLists.txt). The model fixtures are
# compiler input kept for their disassembly, not part of any build
# (tests/model/README.md).
set(scada_check_excludes
  --exclude tools/check/tests/fixtures
  --exclude tests/sanitizer-fixtures
  --exclude tests/model/fixtures)
add_custom_target(check
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scada_check.py"
    --source-dir "${PROJECT_SOURCE_DIR}"
    --build-dir "${PROJECT_BINARY_DIR}"
    ${scada_check_excludes}
    ${scada_check_tidy_base}
    ${scada_check_decisions_base}
    ${scada_check_split}
    ${scada_check_tools}
  COMMENT "Checking format, lint, banned functions, SCADA_RT and the decisions log"
  USES_TERMINAL
  VERBATIM)

if(BUILD_TESTING)
  # The interpreter is named by its path, not by its imported target: these
  # are tools of the build machine, and CTest would run an imported target
  # under the emulator of a cross build.
  add_test(NAME scada-check-test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_test.py" ${scada_check_tools})
  # About 15 s, most of it in clang-tidy; longer on a loaded machine.
  set_tests_properties(scada-check-test PROPERTIES LABELS unit TIMEOUT 300)
  # The decisions check and the split of the log (D-352): no tool but Python.
  add_test(NAME scada-check-decisions-test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/decisions_test.py")
  set_tests_properties(scada-check-decisions-test PROPERTIES
    LABELS unit TIMEOUT 60)
  # The selection of the units clang-tidy lints on a pull request. It
  # compiles small files with the C++ compiler of this build to get their
  # dependencies.
  add_test(NAME scada-check-selection-test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/selection_test.py"
      --compiler "${CMAKE_CXX_COMPILER}" ${scada_check_tools})
  set_tests_properties(scada-check-selection-test PROPERTIES
    LABELS unit TIMEOUT 120)
  # The split of the lint across the jobs of the pipeline (D-68), on its
  # own lists and on the translation units of the source tree, found as the
  # check target finds them. No tools; under a second.
  add_test(NAME scada-check-shares-test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/shares_test.py"
      --source-dir "${PROJECT_SOURCE_DIR}"
      ${scada_check_excludes})
  set_tests_properties(scada-check-shares-test PROPERTIES
    LABELS unit TIMEOUT 60)
  # The rule of the perf tests' shares (D-270), on made-up lists: each way
  # of breaking it fails. Under a second.
  add_test(NAME scada-check-perf-shares-test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/perf_shares_test.py")
  set_tests_properties(scada-check-perf-shares-test PROPERTIES
    LABELS unit TIMEOUT 60)
  # The pipeline's scope (#581, D-368), on made-up diffs: docs only, a
  # path outside docs/, the full label, a push and a dispatch. Under a
  # second.
  add_test(NAME scada-check-ci-scope-test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/ci_scope_test.py")
  set_tests_properties(scada-check-ci-scope-test PROPERTIES
    LABELS unit TIMEOUT 60)
  # The documentation's link check (#581, D-368), on made-up pages: a
  # missing file, a missing anchor, a link out of the repository; URLs and
  # code are not checked. Under a second.
  add_test(NAME scada-check-doc-links-test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/doc_links_test.py")
  set_tests_properties(scada-check-doc-links-test PROPERTIES
    LABELS unit TIMEOUT 60)
  # The contracts' version check (#581 part C, D-368), on made-up trees:
  # the header against the newest change-log file, each kind of gap, a
  # withdrawn version, the reservation table. Under a second.
  add_test(NAME scada-check-contract-versions-test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/contract_versions_test.py")
  set_tests_properties(scada-check-contract-versions-test PROPERTIES
    LABELS unit TIMEOUT 60)
  # The fuzz build's check that it made every fuzz test's executable
  # (D-280), on made-up lists: each way of missing one fails. Under a second.
  add_test(NAME scada-check-fuzz-targets-test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz_targets_test.py")
  set_tests_properties(scada-check-fuzz-targets-test PROPERTIES
    LABELS unit TIMEOUT 60)
  # The Clang presets pick the compiler and nothing else (D-295), on
  # made-up preset files and on the project's own. Under a second.
  add_test(NAME scada-check-clang-presets-test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/clang_presets_test.py"
      --presets "${PROJECT_SOURCE_DIR}/CMakePresets.json")
  set_tests_properties(scada-check-clang-presets-test PROPERTIES
    LABELS unit TIMEOUT 60)
endif()
