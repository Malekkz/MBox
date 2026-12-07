# The Modbus TCP simulator (driver interface contract 14; decision D-243): a
# test tool, never part of the product image.
scada_add_library(scada-modbus-sim
  SOURCES
    src/command.cpp
    src/device.cpp
    src/frame.cpp
    src/options.cpp
    src/run.cpp
    src/server.cpp
  DEPENDS scada::common)

if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(fuzz)
endif()
