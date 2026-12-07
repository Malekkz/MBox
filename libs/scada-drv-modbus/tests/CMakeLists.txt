scada_add_test(scada-drv-modbus-unit-test KIND unit
  SOURCES frame_test.cpp
  DEPENDS scada::drv-modbus)
