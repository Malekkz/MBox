scada_add_test(scada-tag-unit-test KIND unit
  SOURCES
    alive_file_test.cpp
    alive_keeper_test.cpp
    attachment_test.cpp
    c_api_test.cpp
    change_ring_test.cpp
    foreign_layout_processes_test.cpp
    generation_host_test.cpp
    handle_test.cpp
    header_builder_test.cpp
    header_view_test.cpp
    interrupted_test.cpp
    map_status_test.cpp
    layout_test.cpp
    list_directory_test.cpp
    name_hash_test.cpp
    observer_test.cpp
    owner_threads_test.cpp
    own_region_test.cpp
    peer_regions_test.cpp
    proc_region_test.cpp
    queue_test.cpp
    region_file_test.cpp
    regions_refused_test.cpp
    retain_file_test.cpp
    retain_keeper_test.cpp
    retain_power_loss_test.cpp
    retain_restore_test.cpp
    retain_writer_test.cpp
    subscription_test.cpp
    tag_access_test.cpp
    tag_record_test.cpp
    tag_set_json_test.cpp
    tag_set_json_writer_test.cpp
    tag_set_test.cpp
    tagd_owner_test.cpp
    types_test.cpp
  # The longest suites as CTest tests of their own: together the binary
  # took 129 s against its 120 s limit on a loaded host (PR 373).
  SUITES EveryPath/MoveSweep MovedKeeper Keeper
  # scada::test-support: the scheduling policy of the retain writer (#544).
  DEPENDS scada::tag scada::test-support)
# The count limits of a tag set: a time limit of their own, apart from the
# unit tests above (#164).
scada_add_test(scada-tag-limits-test KIND unit
  SOURCES tag_set_limits_test.cpp
  DEPENDS scada::tag)
target_include_directories(scada-tag-limits-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# A limit for a hung binary, not a bound: about 35 s unloaded, most of it
# fixed waits of tests, and more under load (decision D-56).
# observe_as_nobody runs a process as nobody, as libscada-confchild's tests
# run their children: with RLIMIT_NPROC 1 on those children, never at the
# same time (the systems review of PR 250).
# The same limit for each part as for the whole binary before the split.
set_tests_properties(
  scada-tag-unit-test.EveryPath/MoveSweep
  scada-tag-unit-test.MovedKeeper
  scada-tag-unit-test.Keeper
  scada-tag-unit-test.others
  PROPERTIES TIMEOUT 120 RESOURCE_LOCK scada-check-user)
# The headers in src/ are private to the library.
target_include_directories(scada-tag-unit-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# scada_tag_notify_wake neither allocates nor maps (D-331): a program of its
# own, which replaces the global allocator and wraps the C library's
# allocator and mmap to count. Not in the sanitizer builds, whose runtime
# allocates on its own.
if(NOT SCADA_SANITIZER)
  scada_add_test(scada-tag-wake-alloc-test KIND unit
    SOURCES wake_alloc_test.cpp
    DEPENDS scada::tag)
  target_include_directories(scada-tag-wake-alloc-test
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
  target_link_options(scada-tag-wake-alloc-test PRIVATE
    "LINKER:--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=mmap")
endif()

# The observer of the MapStatus unit tests (#117): a program of its own,
# run by fork and exec, so that its heap does not depend on the tests run
# before it (#321). Not installed.
add_executable(scada-tag-test-map-status-child
  map_status_child/map_status_child_main.cpp)
target_link_libraries(scada-tag-test-map-status-child PRIVATE scada::tag)
scada_target_defaults(scada-tag-test-map-status-child)
add_dependencies(scada-tag-unit-test scada-tag-test-map-status-child)
target_compile_definitions(scada-tag-unit-test PRIVATE
  SCADA_TAG_MAP_STATUS_CHILD="$<TARGET_FILE:scada-tag-test-map-status-child>")

# Stands in for a service in the integration tests: it attaches through the
# C interface. It uses the private headers, as the unit tests do, to leave a
# tag record as a killed writer does, and is not installed.
add_executable(scada-tag-test-peer peer/peer_main.cpp)
target_link_libraries(scada-tag-test-peer PRIVATE scada::tag)
target_include_directories(scada-tag-test-peer
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
scada_target_defaults(scada-tag-test-peer)

# Writes a tag from two threads, which contract 13.2 forbids, for the test
# of the check in a debug build. Writing at a rate is scada-sim's job
# (libs/scada-sim). Not installed.
add_executable(scada-tag-test-writer writer/writer_main.cpp)
target_link_libraries(scada-tag-test-writer PRIVATE scada::tag)
scada_target_defaults(scada-tag-test-writer)

# The program conformance test 22 traces: it calls the real-time safe
# functions between two markers and counts its own allocations. Not
# installed.
add_executable(scada-tag-rt-probe probe/rt_probe_main.cpp)
target_link_libraries(scada-tag-rt-probe
  PRIVATE scada::tag scada::test-support)
scada_target_defaults(scada-tag-rt-probe)

# Measures the sequence lock on the machine it runs on: the time of the 64
# read attempts, of one write, and the rate of reads that give up (issue
# #40, decision D-31). It uses the private headers. Not installed. The two
# short runs keep it working; the pipeline job `arm64-measurements` runs it
# at length.
add_executable(scada-tag-seqlock-bench bench/seqlock_bench_main.cpp)
target_link_libraries(scada-tag-seqlock-bench PRIVATE scada::tag)
target_include_directories(scada-tag-seqlock-bench
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
scada_target_defaults(scada-tag-seqlock-bench)
add_test(NAME scada-tag-seqlock-bench-timings
  COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR}
    $<TARGET_FILE:scada-tag-seqlock-bench> timings 10000)
add_test(NAME scada-tag-seqlock-bench-load
  COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR}
    $<TARGET_FILE:scada-tag-seqlock-bench> load string 16 0 2 1)
set_tests_properties(scada-tag-seqlock-bench-timings
  scada-tag-seqlock-bench-load PROPERTIES LABELS perf TIMEOUT 60)
scada_perf_share(SHARE 2 TARGETS scada-tag-seqlock-bench
  TESTS scada-tag-seqlock-bench-timings scada-tag-seqlock-bench-load)

# The time and memory of scada-tagd's single pass over the retain directory
# at the reference load and at the bound of 1,023 other owners' files,
# against the 5 s of a data-plane restart (decision D-279, #351).
scada_add_test(scada-tag-retain-pass-perf-test KIND perf PERF_SHARE 2
  SOURCES perf/retain_pass_perf_test.cpp
  DEPENDS scada::tag)
target_include_directories(scada-tag-retain-pass-perf-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# The marks of a restart that reuses its regions at the reference load
# (decision D-369, #136 ruling c23.1).
scada_add_test(scada-tag-reattach-mark-perf-test KIND perf
  SOURCES perf/reattach_mark_perf_test.cpp
  DEPENDS scada::tag scada::conf scada::test-support)
target_include_directories(scada-tag-reattach-mark-perf-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src" "${CMAKE_CURRENT_SOURCE_DIR}")

# One end of a reliable queue in the integration tests: posts, consumes,
# holds a record, or drives a cmd queue. Not installed.
add_executable(scada-tag-test-queue queue_peer/queue_peer_main.cpp)
target_link_libraries(scada-tag-test-queue PRIVATE scada::tag)
scada_target_defaults(scada-tag-test-queue)

# A process that writes a retained counter and follows a generation change,
# for the integration tests of retained values (contract, sections 11.3 and
# 12). Not installed.
add_executable(scada-tag-test-crosser crosser/crosser_main.cpp)
target_link_libraries(scada-tag-test-crosser PRIVATE scada::tag)
scada_target_defaults(scada-tag-test-crosser)
add_executable(scada-tag-test-retainer retainer/retainer_main.cpp)
target_link_libraries(scada-tag-test-retainer PRIVATE scada::tag)
scada_target_defaults(scada-tag-test-retainer)

# GenerationHost::start and change without memory (#331, D-262): a program
# whose operator new fails at the Nth allocation on demand. Not the fuzz
# build. In every other one, the sanitizer builds included (the review of
# PR 343): the replaced operator new and delete take their blocks from
# malloc and free, which the sanitizer runtimes still intercept.
if(NOT SCADA_SANITIZER STREQUAL "fuzz")
  scada_add_test(scada-tag-host-alloc-test KIND unit
    SOURCES host_alloc_fault_test.cpp
    # Each part under its 60 s limit on a loaded host (PR 373).
    SUITES HostAllocRetain HostAllocStop
    DEPENDS scada::tag)
  target_include_directories(scada-tag-host-alloc-test
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
  if(SCADA_SANITIZER STREQUAL "address-undefined")
    # The block a replaced operator new takes from malloc is given back
    # by the replaced operator delete with free: a pair AddressSanitizer
    # reports as alloc-dealloc-mismatch, as it cannot see the replacement.
    # Off for this test only; the later value of the variable wins.
    set_property(TEST scada-tag-host-alloc-test.HostAllocRetain
      scada-tag-host-alloc-test.HostAllocStop scada-tag-host-alloc-test.others
      APPEND PROPERTY ENVIRONMENT
      "ASAN_OPTIONS=detect_leaks=1:detect_stack_use_after_return=1:alloc_dealloc_mismatch=0")
  endif()
endif()
