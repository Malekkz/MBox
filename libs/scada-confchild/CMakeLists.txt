scada_add_library(scada-confchild
  SOURCES
    src/check_user.cpp
    src/child.cpp
  DEPENDS scada::common)

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
