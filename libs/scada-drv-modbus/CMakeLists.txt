scada_add_library(scada-drv-modbus
  SOURCES
    src/frame.cpp
  DEPENDS scada::driver)

if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(fuzz)
endif()
