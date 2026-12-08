scada_add_library(scada-drv-modbus
  SOURCES
    src/configure.cpp
    src/frame.cpp
    src/process.cpp
    src/protocol.cpp
    src/run.cpp
    src/writes.cpp
  DEPENDS scada::driver scada::conf scada::common)

if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(fuzz)
endif()
