# Tests that span several components, and what they share. Unit tests live in
# the tests/ directory of their component. See README.md for the layout.
if(NOT BUILD_TESTING)
  return()
endif()

# Every conformance test of the tag database contract is automated and
# listed in conformance.md (issue P1-12, decision D-57).
add_test(NAME scada-conformance-index
  COMMAND "${CMAKE_COMMAND}"
    "-DCONTRACT=${PROJECT_SOURCE_DIR}/docs/contracts/tag-database.md"
    "-DINDEX=${CMAKE_CURRENT_SOURCE_DIR}/conformance.md"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/conformance_index_check.cmake")
set_tests_properties(scada-conformance-index PROPERTIES LABELS unit TIMEOUT 60)

# The criterion of contract section 16 for SCADA_E_BUSY is a property of the
# code that ships: an optimised build without a sanitizer gates on it, the
# other builds report the rate only (decision D-57). Conformance tests 26
# (integration/) and 27 (perf/) read it as SCADA_TAG_BUSY_GATE (D-318).
set(busy_gate 0)
if(CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo)$"
    AND SCADA_SANITIZER STREQUAL "")
  set(busy_gate 1)
endif()

add_subdirectory(support)
add_subdirectory(integration)
add_subdirectory(install)
add_subdirectory(perf)
add_subdirectory(model)
add_subdirectory(fuzz-sample)
add_subdirectory(sanitizer-fixtures)
