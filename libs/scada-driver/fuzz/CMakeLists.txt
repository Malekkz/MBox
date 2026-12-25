scada_add_fuzz_target(sample_processing_fuzz
  SOURCES sample_processing_fuzz.cpp
  DEPENDS scada::driver)

# The corpus must reach GOOD and UNCERTAIN writes, substitutes and holds,
# not only pass (#165): its replay fails when a quality or a path is never
# seen.
if(SCADA_SANITIZER STREQUAL "fuzz")
  set(reach_command sample_processing_fuzz -runs=0)
else()
  set(reach_command sample_processing_fuzz)
endif()
add_test(NAME sample_processing_fuzz-reach
  COMMAND ${reach_command}
    "${CMAKE_CURRENT_SOURCE_DIR}/corpus/sample_processing_fuzz")
set_tests_properties(sample_processing_fuzz-reach PROPERTIES
  LABELS unit
  TIMEOUT 60
  ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};SCADA_FUZZ_REACH=1")

scada_add_fuzz_target(tzif_fuzz
  SOURCES tzif_fuzz.cpp
  DEPENDS scada::driver)

scada_add_fuzz_target(text_pattern_fuzz
  SOURCES text_pattern_fuzz.cpp
  DEPENDS scada::driver)

scada_add_fuzz_target(identity_text_fuzz
  SOURCES identity_text_fuzz.cpp
  DEPENDS scada::driver)

# The check mode (CS 13.1; D-211): what it writes, the reader takes back.
scada_add_fuzz_target(check_fuzz
  SOURCES check_fuzz.cpp
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests/test_protocol.cpp
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests/test_protocol_configure.cpp
  DEPENDS scada::driver scada::conf)
target_include_directories(check_fuzz PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)

# What scada-io's stop step reads of scada-io's runtime directory (D-354).
scada_add_fuzz_target(running_config_fuzz
  SOURCES running_config_fuzz.cpp
  DEPENDS scada::driver)
target_include_directories(running_config_fuzz PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/src)
