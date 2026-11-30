# Configures the link fixture with one link and checks the outcome.
#
#   cmake -DSOURCE_DIR=... -DBINARY_DIR=... -DGENERATOR=... -DMODULE_DIR=...
#         [-DLINK=<target>] [-DEXPECT_ERROR=<regex>] -P run_link_case.cmake

file(REMOVE_RECURSE "${BINARY_DIR}")
string(REPLACE "@<" "$<" link "${LINK}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -S "${SOURCE_DIR}" -B "${BINARY_DIR}"
    -G "${GENERATOR}"
    "-DSCADA_CMAKE_DIR=${MODULE_DIR}"
    "-DFIXTURE_LINK=${link}"
  RESULT_VARIABLE result
  OUTPUT_VARIABLE output
  ERROR_VARIABLE output)
if(DEFINED EXPECT_ERROR)
  if(result EQUAL 0)
    message(FATAL_ERROR "Configuration succeeded but had to fail.\n${output}")
  endif()
  if(NOT output MATCHES "${EXPECT_ERROR}")
    message(FATAL_ERROR "Configuration failed without the expected message "
      "'${EXPECT_ERROR}'.\n${output}")
  endif()
  return()
endif()
if(NOT result EQUAL 0)
  message(FATAL_ERROR "Configuration failed.\n${output}")
endif()
