scada_add_fuzz_target(frame_fuzz
  SOURCES frame_fuzz.cpp
  DEPENDS scada::drv-modbus)

# The Modbus `configure` over expanded files (DI conformance test 33).
scada_add_fuzz_target(configure_fuzz
  SOURCES configure_fuzz.cpp
  DEPENDS scada::drv-modbus scada::driver scada::conf)

# The Modbus `frame_state` and `decode` over every address shape (DI
# conformance test 33).
scada_add_fuzz_target(decode_fuzz
  SOURCES decode_fuzz.cpp
  DEPENDS scada::drv-modbus scada::driver)
