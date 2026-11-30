scada_add_library(scada-confchild
  SOURCES
    src/check_user.cpp
    src/child.cpp
  DEPENDS scada::common)

# No data limit for a child is a build setting of the sanitizer builds
# only (13.1): every other build refuses it at run time.
if(NOT SCADA_SANITIZER STREQUAL "")
  target_compile_definitions(libscada-confchild PRIVATE
    SCADA_CONFCHILD_SANITIZER_BUILD)
endif()

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
