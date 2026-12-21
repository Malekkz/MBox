scada_add_test(scada-io-unit-test KIND unit
  SOURCES
    corpus_test.cpp
    describe_test.cpp
    hal_test.cpp
    process_test.cpp
    profile_test.cpp
    sim_command_test.cpp
    sim_hal_test.cpp
    sim_layout_test.cpp
    sim_state_test.cpp
    sim_tool_test.cpp
  DEPENDS scada::io scada::driver scada::conf scada::test-support)
# The framework's compile fixture (`compile_fixture.h`) reads YAML into an
# expanded file; `src/` holds the simulator's test hook (simulator.h).
target_include_directories(scada-io-unit-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests
  ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_compile_definitions(scada-io-unit-test PRIVATE
  "SCADA_CONF_CORPUS_DIR=\"${PROJECT_SOURCE_DIR}/libs/scada-conf/tests/corpus\"")

# Two processes on one simulator state (DI 14; D-307): the control tool run
# as its own process, and the backend in the test's.
set(io_sim_command ${CMAKE_CROSSCOMPILING_EMULATOR}
  "$<TARGET_FILE:scada-io-sim>")
list(JOIN io_sim_command "|" io_sim_command)
scada_add_test(scada-io-sim-process-test KIND integration
  SOURCES sim_process_test.cpp
  DEPENDS scada::io scada::driver scada::conf scada::test-support
  ENVIRONMENT "SCADA_IO_SIM_COMMAND=${io_sim_command}")
add_dependencies(scada-io-sim-process-test scada-io-sim)
target_include_directories(scada-io-sim-process-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
target_compile_definitions(scada-io-sim-process-test PRIVATE
  "SCADA_CONF_CORPUS_DIR=\"${PROJECT_SOURCE_DIR}/libs/scada-conf/tests/corpus\"")
