# A test-only seam must not be used by production code (D-410): the scan
# runner's `start_helpers_for_tests`, which lets a unit test make a helper's
# start fail, is called only from files under a `tests/` directory. The
# failing starts are the tests' own functions, so no production program
# carries fault code; this check keeps any production source from calling
# the seam. Run as a CTest test:
#
#   cmake -DSOURCE_DIR=<source dir> -P test_only_seam_check.cmake
#
# Fails, naming each file and line, when a C or C++ source outside every
# `tests/` directory calls the seam. Its declaration (`void
# start_helpers_for_tests(`) is not a call.
set(seam "start_helpers_for_tests")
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
  if(source MATCHES "/tests/")
    continue()
  endif()
  file(STRINGS "${source}" lines REGEX "${seam}")
  foreach(line IN LISTS lines)
    math(EXPR seen "${seen} + 1")
    if(line MATCHES "${seam}[ \t]*\\(" AND
        NOT line MATCHES "void[ \t]+${seam}[ \t]*\\(")
      string(STRIP "${line}" line)
      # A `;` would split the list.
      string(REPLACE ";" "" line "${line}")
      list(APPEND found "${source}: ${line}")
    endif()
  endforeach()
endforeach()
if(seen EQUAL 0)
  # The declaration at least: a check that cannot see the seam fails too.
  message(FATAL_ERROR "no source outside tests/ names ${seam}: the check "
    "sees nothing (D-410)")
endif()
if(found)
  list(JOIN found "\n  " text)
  message(FATAL_ERROR "${seam}, a test-only seam, is called outside "
    "tests/ (D-410):\n  ${text}")
endif()
