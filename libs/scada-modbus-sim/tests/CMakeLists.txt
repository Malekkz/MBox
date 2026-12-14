scada_add_test(scada-modbus-sim-unit-test KIND unit
  SOURCES sim_test.cpp rtu_sim_test.cpp
  DEPENDS scada::modbus-sim)

# The executable over real sockets (DI 14), as the driver's tests will use it.
set(modbus_sim_command ${CMAKE_CROSSCOMPILING_EMULATOR}
  "$<TARGET_FILE:scada-modbus-sim>")
list(JOIN modbus_sim_command "|" modbus_sim_command)
scada_add_test(scada-modbus-sim-process-test KIND integration
  SOURCES sim_process_test.cpp line_client_test.cpp
  DEPENDS scada::common scada::test-support
  ENVIRONMENT "SCADA_MODBUS_SIM_COMMAND=${modbus_sim_command}")
add_dependencies(scada-modbus-sim-process-test scada-modbus-sim)
