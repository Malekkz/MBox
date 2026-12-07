scada_add_fuzz_target(frame_fuzz
  SOURCES frame_fuzz.cpp
  DEPENDS scada::drv-modbus)
