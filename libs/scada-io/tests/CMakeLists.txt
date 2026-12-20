scada_add_test(scada-io-unit-test KIND unit
  SOURCES
    corpus_test.cpp
    describe_test.cpp
    hal_test.cpp
    profile_test.cpp
    sim_command_test.cpp
    sim_hal_test.cpp
    sim_layout_test.cpp
    sim_state_test.cpp
  DEPENDS scada::io scada::driver scada::conf scada::test-support)
# The framework's compile fixture (`compile_fixture.h`) reads YAML into an
# expanded file; `src/` holds the simulator's test hook (simulator.h).
target_include_directories(scada-io-unit-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests
  ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_compile_definitions(scada-io-unit-test PRIVATE
  "SCADA_CONF_CORPUS_DIR=\"${PROJECT_SOURCE_DIR}/libs/scada-conf/tests/corpus\"")
