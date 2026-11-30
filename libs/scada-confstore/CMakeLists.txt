scada_add_library(scada-confstore
  SOURCES
    src/codec.cpp
    src/layout.cpp
    src/lock.cpp
    src/records.cpp
    src/store.cpp
  DEPENDS scada::common)

if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(fuzz)
endif()
