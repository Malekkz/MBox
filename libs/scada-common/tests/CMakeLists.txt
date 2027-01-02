scada_add_test(scada-common-unit-test KIND unit
  SOURCES
    clock_test.cpp
    core_dump_test.cpp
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
    stack_prefault_test.cpp
    status_test.cpp
    thread_policy_test.cpp
    utc_time_test.cpp
  # scada::test-support for its check of a Unix socket path (#435).
  DEPENDS scada::common scada::test-support
  # Leaving SCHED_IDLE needs CAP_SYS_NICE or room in RLIMIT_NICE's hard
  # limit: without either, its suite skips the program (77; #544, D-349).
  SUITES ThreadPolicyLeavingIdle)
set_tests_properties(scada-common-unit-test.ThreadPolicyLeavingIdle
  PROPERTIES SKIP_RETURN_CODE 77)
# log_internal.h: helpers that are not part of the public interface.
target_include_directories(scada-common-unit-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
# Where LargeAllocator puts a block at its threshold, observed (D-240
# amended, #485): this program's mmap and munmap are wrapped and counted.
# In every build, the sanitizer builds too: only this program's own calls
# are wrapped.
scada_add_test(scada-common-large-placement-test KIND unit
  SOURCES large_placement_test.cpp
  DEPENDS scada::common)
target_link_options(scada-common-large-placement-test PRIVATE
  "LINKER:--wrap=mmap,--wrap=munmap")
# The drivers' drop-in, whose mmap threshold LargeAllocator's equals (D-240
# amended, D-263).
target_compile_definitions(scada-common-unit-test PRIVATE
  "SCADA_DRIVER_ENVIRONMENT_DROPIN=\"${PROJECT_SOURCE_DIR}/deploy/systemd/scada-drv-.service.d/environment.conf\"")

# The first UTC time a fresh process formats, and what it leaves allocated
# (D-315). mallinfo2 is in glibc from 2.33; without it the probe says so
# and the test fails, as the driver's heap probe does (D-261). Under the
# sanitizers, which replace malloc, mallinfo2 reads +0 whatever is
# allocated: only builds without a sanitizer check it.
include(CheckSymbolExists)
check_symbol_exists(mallinfo2 "malloc.h" SCADA_HAVE_MALLINFO2)
add_executable(scada-common-utc-probe utc_probe_main.cpp)
target_link_libraries(scada-common-utc-probe PRIVATE scada::common)
target_include_directories(scada-common-utc-probe
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_compile_definitions(scada-common-utc-probe PRIVATE
  "SCADA_HAVE_MALLINFO2=$<BOOL:${SCADA_HAVE_MALLINFO2}>")
scada_target_defaults(scada-common-utc-probe)
add_dependencies(scada-common-unit-test scada-common-utc-probe)
target_compile_definitions(scada-common-unit-test PRIVATE
  "SCADA_UTC_PROBE_COMMAND=\"$<TARGET_FILE:scada-common-utc-probe>\"")
