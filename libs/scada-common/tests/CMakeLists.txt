scada_add_test(scada-common-unit-test KIND unit
  SOURCES
    clock_test.cpp
    fd_test.cpp
    json_strings_test.cpp
    large_allocator_test.cpp
    log_sink_test.cpp
    log_queue_test.cpp
    log_ring_test.cpp
    log_test.cpp
    mapped_region_test.cpp
    realtime_test.cpp
    result_test.cpp
    sha256_test.cpp
    status_test.cpp
  # scada::test-support for its check of a Unix socket path (#435).
  DEPENDS scada::common scada::test-support)
# log_internal.h: helpers that are not part of the public interface.
target_include_directories(scada-common-unit-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
