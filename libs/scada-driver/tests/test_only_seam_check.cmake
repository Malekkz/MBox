# A test-only seam must not be used by production code (D-410): the scan
# runner's `start_helpers_for_tests`, which lets a unit test make a helper's
# start fail, is named only in files under a `tests/` directory. The
# failing starts are the tests' own functions, so no production program
# carries fault code; this check keeps any production source from using
# the seam. Run as a CTest test:
#
#   cmake -DSOURCE_DIR=<source dir> [-DSEAM=<name>] -P test_only_seam_check.cmake
#
# SEAM names another test-only member checked the same way, whose
# declaration is `void <name>(`: `scada::io::IoHal`'s descriptor limit for
# tests (D-415; C++'s condition on PR 693). Without it, the scan runner's.
#
# Fails, naming each file and line, when a C or C++ source outside every
# `tests/` directory names the seam on any line but its one declaration
# (`void start_helpers_for_tests(`): a call, the member's address and a
# comment alike (#685). A `tests/` directory is matched in the path
# relative to SOURCE_DIR, so a checkout under a directory of that name is
# still checked (#685).
if(DEFINED SEAM)
  set(seam "${SEAM}")
else()
  set(seam "start_helpers_for_tests")
endif()
file(GLOB_RECURSE sources
  "${SOURCE_DIR}/libs/*.h" "${SOURCE_DIR}/libs/*.hpp"
  "${SOURCE_DIR}/libs/*.c" "${SOURCE_DIR}/libs/*.cc"
  "${SOURCE_DIR}/libs/*.cpp"
  "${SOURCE_DIR}/services/*.h" "${SOURCE_DIR}/services/*.hpp"
  "${SOURCE_DIR}/services/*.c" "${SOURCE_DIR}/services/*.cc"
  "${SOURCE_DIR}/services/*.cpp"
  "${SOURCE_DIR}/tools/*.h" "${SOURCE_DIR}/tools/*.hpp"
  "${SOURCE_DIR}/tools/*.c" "${SOURCE_DIR}/tools/*.cc"
  "${SOURCE_DIR}/tools/*.cpp")
set(found "")
set(seen 0)
foreach(source IN LISTS sources)
  file(RELATIVE_PATH relative "${SOURCE_DIR}" "${source}")
  if(relative MATCHES "(^|/)tests/")
    continue()
  endif()
  file(STRINGS "${source}" lines REGEX "${seam}")
  foreach(line IN LISTS lines)
    math(EXPR seen "${seen} + 1")
    if(NOT line MATCHES "void[ \t]+${seam}[ \t]*\\(")
      string(STRIP "${line}" line)
      # A `;` would split the list.
      string(REPLACE ";" "" line "${line}")
      list(APPEND found "${relative}: ${line}")
    endif()
  endforeach()
endforeach()
if(seen EQUAL 0)
  # The declaration at least: a check that cannot see the seam fails too.
  message(FATAL_ERROR "no source outside tests/ names ${seam}: the check "
    "sees nothing (D-410, D-415)")
endif()
if(found)
  list(JOIN found "\n  " text)
  message(FATAL_ERROR "${seam}, a test-only seam, is named outside "
    "tests/ (D-410, D-415):\n  ${text}")
endif()
