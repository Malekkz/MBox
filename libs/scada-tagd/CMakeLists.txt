scada_add_library(scada-tagd
  SOURCES src/active_follower.cpp src/active_watch.cpp src/failing_wait.cpp
    src/late_log.cpp src/refused_record.cpp src/report_log.cpp src/suspend.cpp
    src/tagd.cpp src/wait.cpp
  # libscada-confstore's read-only side opens `active` and reads meta.json,
  # so that the store has one strict parser of it (D-227). The store's
  # writer and the commands stay out (the link checks in the top-level
  # CMakeLists.txt).
  DEPENDS scada::confstore scada::service scada::tag)

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
