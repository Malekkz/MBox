scada_add_test(scada-tagd-unit-test KIND unit
  SOURCES active_follower_test.cpp active_watch_test.cpp failing_wait_test.cpp
    late_log_test.cpp report_log_test.cpp
    suspend_test.cpp tagd_test.cpp wait_test.cpp
  DEPENDS scada::tagd scada::test-support)
# The headers in src/ are private to the library.
target_include_directories(scada-tagd-unit-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# The refusal record read back with scada-conf's own reader (13.5, D-227).
# Only this test links libscada-confcommit; libscada-tagd and scada-tagd
# never do (D-190's link checks).
scada_add_test(scada-tagd-refused-test KIND unit
  SOURCES refused_record_test.cpp
  DEPENDS scada::tagd scada::confcommit)
target_include_directories(scada-tagd-refused-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# scada-tagd with a retain writer that hangs in fsync, for the integration
# test of the bounded stop (decision D-59). Test code; not installed.
add_executable(scada-tagd-test-hung-writer hung_writer/hung_writer_main.cpp)
target_link_libraries(scada-tagd-test-hung-writer PRIVATE scada::tagd scada::tag)
target_include_directories(scada-tagd-test-hung-writer
  PRIVATE "${PROJECT_SOURCE_DIR}/libs/scada-tag/src")
scada_target_defaults(scada-tagd-test-hung-writer)

# scada-tagd whose clock reads not synchronised at start, for the
# integration tests of the wait for the clock (decision D-171). Test code;
# not installed.
add_executable(scada-tagd-test-clock-wait clock_wait/clock_wait_main.cpp)
target_link_libraries(scada-tagd-test-clock-wait PRIVATE scada::tagd scada::tag)
target_include_directories(scada-tagd-test-clock-wait
  PRIVATE "${PROJECT_SOURCE_DIR}/libs/scada-tag/src")
scada_target_defaults(scada-tagd-test-clock-wait)

# scada-tagd with a short period for the WARNING of a start's wait that
# keeps failing, for its integration tests (decision D-321). Test code; not
# installed.
add_executable(scada-tagd-test-failing-wait failing_wait/failing_wait_main.cpp)
target_link_libraries(scada-tagd-test-failing-wait PRIVATE scada::tagd)
scada_target_defaults(scada-tagd-test-failing-wait)
