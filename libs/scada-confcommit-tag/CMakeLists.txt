# The scada_tag_observe wrapper of the observer of the apply, alone, so that
# libscada-confcommit needs no tag library (D-210). scada-tagd and
# libscada-driver never link it (the link checks of the top-level file).
scada_add_library(scada-confcommit-tag
  SOURCES src/tag_reports.cpp
  DEPENDS scada::confcommit scada::tag)

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
