# The conformance index of libscada-driver (conformance.md) matches section
# 15 of the driver interface contract and names tests that exist (D-231,
# D-236).
add_test(NAME scada-driver-conformance-index
  COMMAND "${CMAKE_COMMAND}"
    "-DCONTRACT=${PROJECT_SOURCE_DIR}/docs/contracts/driver-interface.md"
    "-DINDEX=${CMAKE_CURRENT_SOURCE_DIR}/../conformance.md"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/conformance_index_check.cmake")
set_tests_properties(scada-driver-conformance-index PROPERTIES
  LABELS unit TIMEOUT 60)

# The checker itself, on small indexes: a value-parameterised test named as
# GoogleTest names it is checked, not taken for a path (#387).
add_test(NAME scada-driver-conformance-index-check
  COMMAND "${CMAKE_COMMAND}"
    "-DCHECKER=${CMAKE_CURRENT_SOURCE_DIR}/conformance_index_check.cmake"
    "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/conformance_index_check_test"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/conformance_index_check_test.cmake")
set_tests_properties(scada-driver-conformance-index-check PROPERTIES
  LABELS unit TIMEOUT 60)

# The scan runner's test-only seam (D-410): no source outside tests/ names
# start_helpers_for_tests but its declaration.
add_test(NAME scada-driver-test-only-seam
  COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/test_only_seam_check.cmake")
set_tests_properties(scada-driver-test-only-seam PROPERTIES
  LABELS unit TIMEOUT 60)
# The check run on fixture trees that lie under this tests/ directory
# (#685): each must find its fixture's use, a call and the member's
# address, in the path relative to the tree.
foreach(use IN ITEMS call address)
  add_test(NAME scada-driver-test-only-seam-${use}
    COMMAND "${CMAKE_COMMAND}"
      "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/seam_fixture/${use}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/test_only_seam_check.cmake")
endforeach()
set_tests_properties(scada-driver-test-only-seam-call PROPERTIES
  LABELS unit TIMEOUT 60
  PASS_REGULAR_EXPRESSION "is named outside tests/.*libs/seam\\.h: host\\.start_helpers_for_tests\\(0\\)")
set_tests_properties(scada-driver-test-only-seam-address PROPERTIES
  LABELS unit TIMEOUT 60
  PASS_REGULAR_EXPRESSION "is named outside tests/.*libs/seam\\.h: inline constexpr auto SEAM = &Host::start_helpers_for_tests")

scada_add_test(scada-driver-unit-test KIND unit
  SOURCES
    compile_health_limit_test.cpp
    compile_keys_test.cpp
    compile_outputs_test.cpp
    compile_rules_test.cpp
    compile_test.cpp
    failure_test.cpp
    hal_test.cpp
    hand_over_order_test.cpp
    fail_safe_test.cpp
    fail_safe_budget_test.cpp
    helper_mailbox_test.cpp
    scan_helper_test.cpp
    scan_engine_test.cpp
    scan_worker_test.cpp
    scan_fail_safe_test.cpp
    scan_open_test.cpp
    scan_slow_call_test.cpp
    scan_move_test.cpp
    scan_health_test.cpp
    local_stop_test.cpp
    scan_rebuild_test.cpp
    channel_end_test.cpp
    kept_lines_test.cpp
    running_config_test.cpp
    stop_step_test.cpp
  scan_orders_test.cpp
    golden_samples_test.cpp
    golden_vectors_test.cpp
    golden_write_test.cpp
    loopback.cpp
    pacing_warnings_test.cpp
    write_list_warnings_test.cpp
    plan_test.cpp
    plan_merging_test.cpp
    reload_test.cpp
    siphash_test.cpp
    point_rules_test.cpp
    sample_processing_test.cpp
    channel_engine_test.cpp
    channel_engine_orders_test.cpp
    channel_engine_read_now_test.cpp
    channel_engine_readback_test.cpp
    channel_engine_identity_test.cpp
    channel_engine_carry_test.cpp
    channel_engine_demotion_bounds_test.cpp
    command_check_test.cpp
    selection_test.cpp
    selection_log_test.cpp
    command_core_test.cpp
    command_core_carry_test.cpp
    write_outcome_test.cpp
    command_link_test.cpp
    event_limit_test.cpp
    event_log_test.cpp
    connections_test.cpp
    diagnostics_test.cpp
    driver_test.cpp
    drv_test_support.cpp
    drv_test_support_test.cpp
    element_test.cpp
    identity_run_test.cpp
    identity_setup_test.cpp
    identity_test.cpp
    identity_text_test.cpp
    check_test.cpp
    pending_texts_test.cpp
    load_test.cpp
    loader_thread_test.cpp
    log_limit_test.cpp
    worker_policy_test.cpp
    worker_orders_test.cpp
    helper_thread_test.cpp
    scheduling_test.cpp
    sim_transport.cpp
    active_watch_test.cpp
    stall_watch_test.cpp
    start_wait_test.cpp
    system_tags_test.cpp
    text_pattern_test.cpp
    test_protocol.cpp
    test_hal.cpp
    test_protocol_configure.cpp
    timing_test.cpp
    tzif_test.cpp
    zone_file_test.cpp
    zone_table_test.cpp
  DEPENDS scada::driver scada::test-support
  # One CTest test for ChannelEngine, the longest suite (23 s of 37 s under
  # TSan), one each for ZoneTable and TextPattern, the next longest (#375),
  # one each for Scheduling, the heaviest of the rest (14.4 s of 36.7 s
  # under TSan), and ActiveWatchTest, which works on the file system
  # (#571, D-364), and one for the others, so that each stays well within
  # the 60 s limit under load (the review of PR 248). `.others-first` takes
  # the ten heaviest of the rest: `.others` took 30.1 s under TSan in CI,
  # past D-270's rule for 60 s (#697, D-413).
  SUITES ChannelEngine ZoneTable TextPattern Scheduling ActiveWatchTest
  OTHERS_FIRST FailSafeBurstTest SlowCallRunnerTest DemotionBounds Logged
    ScanThreadRebuild CheckMode PlanMerging ScanRunnerKeep ScanWorkerTest
    LoadStore)
# D-356's rule (D-364): 2.4 times the slowest TSan runner's time, rounded up
# to 30 s, never above the 60 s of a unit test.
set_tests_properties(scada-driver-unit-test.ActiveWatchTest PROPERTIES
  TIMEOUT 30)
# The compile step's tests read the expanded files that scada-conf's corpus
# pins (D-185).
target_compile_definitions(scada-driver-unit-test PRIVATE
  "SCADA_CONF_CORPUS_DIR=\"${PROJECT_SOURCE_DIR}/libs/scada-conf/tests/corpus\"")
# The tests compute expected values with the same arithmetic as the library
# (a read of the raw value written), so they too are compiled without
# floating-point contraction (decision D-98); otherwise ARM64 fuses the
# test's own multiply and add and the expected value differs in the last
# bit.
target_compile_options(scada-driver-unit-test PRIVATE -ffp-contract=off)
# The pending STRING writes are the library's own (src/pending_texts.h).
target_include_directories(scada-driver-unit-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/src)
target_compile_definitions(scada-driver-unit-test PRIVATE
  "SCADA_DRIVER_GOLDEN_VECTORS=\"${CMAKE_CURRENT_SOURCE_DIR}/golden/driver-vectors.txt\""
  # The loader's zone directory is the build's (load_test.cpp).
  "SCADA_ZONEINFO_DIR=\"${SCADA_ZONEINFO_DIR}\"")

# The property tests of the channel engine and of the planner, over many
# random seeds and plans: each a time limit of its own, apart from the unit
# tests above (#164). Compiled as the unit tests are.
scada_add_test(scada-driver-engine-property-test KIND unit
  SOURCES
    engine_random_test.cpp
    loopback.cpp
    sim_transport.cpp
    test_protocol.cpp
    test_protocol_configure.cpp
  DEPENDS scada::driver)
target_compile_options(scada-driver-engine-property-test
  PRIVATE -ffp-contract=off)
target_include_directories(scada-driver-engine-property-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/src)
# Validation against the compile on random devices (the review of PR 248):
# a test of its own, apart from the unit tests' time limit. Under the
# sanitizers it runs fewer devices of the same seed.
scada_add_test(scada-driver-health-differential-test KIND unit
  SOURCES
    compile_health_differential_test.cpp
    test_protocol.cpp
    test_protocol_configure.cpp
  DEPENDS scada::driver scada::test-support)
if(NOT SCADA_SANITIZER STREQUAL "")
  target_compile_definitions(scada-driver-health-differential-test PRIVATE
    SCADA_TEST_SANITIZER)
endif()
# The check mode under RLIMIT_NPROC 1 runs in a forked child only where no
# sanitizer's runtime starts threads of its own (D-203, D-211).
if(NOT SCADA_SANITIZER STREQUAL "")
  target_compile_definitions(scada-driver-unit-test PRIVATE
    SCADA_TEST_SANITIZER)
endif()
# The compile at the edges of the contract and past them: trees of 65,536
# entries (the review of PR 248), a program of its own. Each companion case
# is a CTest test of its own (#552, D-356): together they took 42-62 s under
# the thread sanitizer on CI and came near 120 s beside other tests; the
# work and the assertions are unchanged. `.others` holds the CompileBounds
# cases. Limits by D-270's rule on the slower of CI's two kinds of tsan
# runner (D-356): a case about 42 s there (27.2 s and 28.5 s on a fast one),
# so 120 s; `.others` at most 23.8 s, so 60 s.
scada_add_test(scada-driver-compile-bounds-test KIND unit
  SOURCES
    compile_bounds_test.cpp
    test_protocol.cpp
    test_protocol_configure.cpp
  DEPENDS scada::driver
  GATES
    CompanionBounds.MoreCompanionsThanASlotHoldsAreRefused
    CompanionBounds.AHealthPointPastWhatASlotHoldsIsRefused)
set_tests_properties(
  scada-driver-compile-bounds-test.CompanionBounds.MoreCompanionsThanASlotHoldsAreRefused
  scada-driver-compile-bounds-test.CompanionBounds.AHealthPointPastWhatASlotHoldsIsRefused
  PROPERTIES TIMEOUT 120)
set_tests_properties(scada-driver-compile-bounds-test.others
  PROPERTIES TIMEOUT 60)
scada_add_test(scada-driver-plan-property-test KIND unit
  SOURCES plan_property_test.cpp
  DEPENDS scada::driver)
target_compile_options(scada-driver-plan-property-test
  PRIVATE -ffp-contract=off)

# How dead devices share a line with live ones, with the default failure
# keys (decision D-138; review G7, N1): minutes of a simulated line.
# 300 s: 114.7 s at most (ARM64; 92.5 s on x86-64), 2.6 times (D-270's
# rule, #505).
scada_add_test(scada-driver-line-perf-test KIND perf
  TIMEOUT 300
  SOURCES
    line_perf_test.cpp
    loopback.cpp
    sim_transport.cpp
    test_protocol.cpp
    test_protocol_configure.cpp
  DEPENDS scada::driver)

# Every zone of the build machine's database against the C library
# (decision D-130). Integration: it reads hundreds of files and takes
# seconds.
scada_add_test(scada-driver-zones-test KIND integration
  SOURCES zone_table_all_zones_test.cpp
  DEPENDS scada::driver)
target_compile_definitions(scada-driver-zones-test PRIVATE
  "SCADA_ZONEINFO_DIR=\"${SCADA_ZONEINFO_DIR}\"")

# The test protocol's simulator as a process of its own (contract 14), for
# the integration test of the real transports.
add_executable(scada-driver-test-sim
  test_sim_main.cpp loopback.cpp test_protocol.cpp
  test_protocol_configure.cpp)
# loopback.cpp checks its inputs with GoogleTest assertions.
target_link_libraries(scada-driver-test-sim PRIVATE scada::driver GTest::gtest)
scada_target_defaults(scada-driver-test-sim)

# The TCP and serial transports across the boundary: real sockets against
# the simulator process and against the test, a pseudo-terminal pair for
# the serial port (decision D-141).
set(sim_command ${CMAKE_CROSSCOMPILING_EMULATOR}
  "$<TARGET_FILE:scada-driver-test-sim>")
list(JOIN sim_command "|" sim_command)
scada_add_test(scada-driver-transport-test KIND integration
  SOURCES
    transport_integration_test.cpp
    loopback.cpp
    sim_transport.cpp
    test_protocol.cpp
    test_protocol_configure.cpp
  DEPENDS scada::driver scada::test-support
  ENVIRONMENT "SCADA_DRIVER_TEST_SIM_COMMAND=${sim_command}"
  # T5 needs IPv6 on the loopback: its suite runs on its own, and a host
  # without it skips the program before the suite's first test (D-294).
  SUITES TcpTransportIpv6)
set_tests_properties(scada-driver-transport-test.TcpTransportIpv6
  PROPERTIES SKIP_RETURN_CODE 77)
add_dependencies(scada-driver-transport-test scada-driver-test-sim)

# A driver process of the test protocol, for the integration tests of the
# driver process in tests/integration (decision D-142). Not installed.
# Its logic is a library of its own, so that the unit tests reach it.
add_library(scada-drv-test-support STATIC drv_test_run.cpp drv_test_support.cpp test_protocol.cpp
  test_protocol_configure.cpp)
target_link_libraries(scada-drv-test-support PUBLIC scada::driver)
target_include_directories(scada-drv-test-support PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR})
scada_target_defaults(scada-drv-test-support)
add_executable(scada-drv-test drv_test_main.cpp)
target_link_libraries(scada-drv-test PRIVATE scada-drv-test-support)
scada_target_defaults(scada-drv-test)
# scada-drv-scan-test: a driver process of local I/O on the test HAL with
# scripted faults, for the integration tests of the scan runner in
# tests/integration (#107 slice 107-c1b1, D-305). Not installed.
add_library(scada-drv-scan-test-support STATIC drv_scan_test_support.cpp
  test_hal.cpp)
target_link_libraries(scada-drv-scan-test-support PUBLIC scada::driver)
target_include_directories(scada-drv-scan-test-support PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR})
scada_target_defaults(scada-drv-scan-test-support)
# Its scan thread's period is read from its sleeps (scan_period_probe.cpp).
add_executable(scada-drv-scan-test drv_scan_test_main.cpp
  scan_period_probe.cpp)
target_link_options(scada-drv-scan-test PRIVATE
  "LINKER:--wrap=clock_nanosleep")
target_link_libraries(scada-drv-scan-test PRIVATE scada-drv-scan-test-support)
scada_target_defaults(scada-drv-scan-test)
# Its command line (D-421).
scada_add_test(scada-drv-scan-test-args-test KIND unit
  SOURCES drv_scan_test_args_test.cpp
  DEPENDS scada-drv-scan-test-support)
# The same driver with a counting operator new (D-240): the guard that the
# large containers stay off the heap. Not in the sanitizer builds, whose
# runtime replaces operator new itself.
if(NOT SCADA_SANITIZER)
  # The counting operator new, an object library so that its replacement
  # is linked into each counted driver whatever it names (D-240).
  add_library(scada-counting-allocator OBJECT counting_allocator.cpp)
  target_link_libraries(scada-counting-allocator PUBLIC scada::common)
  target_include_directories(scada-counting-allocator PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR})
  scada_target_defaults(scada-counting-allocator)
  # The heap probe of both counted drivers (#400, D-261; #485, D-282), an
  # object library as the counting allocator is. Its figures come from
  # mallinfo2 (glibc 2.33 and later); without it the probe answers
  # "unavailable" and the gates fail.
  add_library(scada-heap-probe OBJECT heap_probe.cpp)
  target_link_libraries(scada-heap-probe PUBLIC scada::common)
  target_include_directories(scada-heap-probe PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR})
  scada_target_defaults(scada-heap-probe)
  include(CheckSymbolExists)
  check_symbol_exists(mallinfo2 "malloc.h" SCADA_HAVE_MALLINFO2)
  if(SCADA_HAVE_MALLINFO2)
    target_compile_definitions(scada-heap-probe PRIVATE
      SCADA_HAVE_MALLINFO2=1)
  endif()
  add_executable(scada-drv-test-counted drv_test_counted_main.cpp)
  target_link_libraries(scada-drv-test-counted PRIVATE scada-drv-test-support
    scada-counting-allocator scada-heap-probe)
  scada_target_defaults(scada-drv-test-counted)
endif()

# The order path allocates nothing (DI 2.5, conformance test 3; D-180): a
# program of its own, which replaces the global allocator to count. Not in
# the sanitizer builds, whose runtime allocates on its own.
if(NOT SCADA_SANITIZER)
  scada_add_test(scada-driver-alloc-test KIND unit
    SOURCES
      engine_alloc_test.cpp
      test_protocol.cpp
      test_protocol_configure.cpp
    DEPENDS scada::driver)
  # The C library's allocator counted too (DI conformance test 3, D-236),
  # and every mapping, where LargeAllocator's large blocks come from (D-240).
  target_link_options(scada-driver-alloc-test PRIVATE
    "LINKER:--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=mmap")
  # The scan thread of local I/O allocates nothing (conformance test 3 for
  # scada-io; #287, D-252), counted the same way.
  scada_add_test(scada-driver-scan-alloc-test KIND unit
    SOURCES
      scan_alloc_test.cpp
      test_hal.cpp
    DEPENDS scada::driver scada::test-support)
  target_include_directories(scada-driver-scan-alloc-test PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/src)
  target_link_options(scada-driver-scan-alloc-test PRIVATE
    "LINKER:--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=mmap")
  # A worker's start without memory for its pending STRING writes fails
  # cleanly (D-238): a program whose allocator refuses on demand.
  scada_add_test(scada-driver-room-alloc-test KIND unit
    SOURCES pending_room_alloc_test.cpp
    DEPENDS scada::driver)
  target_include_directories(scada-driver-room-alloc-test PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/src)
endif()

# The memory of the load and compile of the worst valid tree under the
# check mode's RLIMIT_DATA of 512 MiB (the lead's ruling, D-185): a child
# process each run. Release flags only (`ctest --preset perf`); a
# sanitizer's allocator would measure itself.
if(SCADA_SANITIZER STREQUAL "")
  # The command of scada-tagd, as tests/integration gives it: through the
  # emulator in a cross build, the elements separated by `|`.
  set(memory_tagd_command ${CMAKE_CROSSCOMPILING_EMULATOR}
    "$<TARGET_FILE:scada-tagd>")
  list(JOIN memory_tagd_command "|" memory_tagd_command)
  scada_add_test(scada-driver-reload-digest-perf-test KIND perf
    SOURCES
      reload_digest_perf_test.cpp
      loopback.cpp
      sim_transport.cpp
      test_protocol.cpp
      test_protocol_configure.cpp
    DEPENDS scada::driver scada::test-support)
  # One CTest test per gate (#426): the gates together take about 375 s
  # on an ordinary runner (PR 424's base), too near the 600 s limit of one
  # test, the longest gate about 63 s. Quick cases (the drop-in reader's)
  # run in `.others`. The worst tree's settle gate is registered below, per
  # driver, and left out of `.others`.
  set(worst_settle_gate
    GenerationChangeMemory.TwentyChangesOfTheWorstTreeUnderTheDeployedEnvironmentSettle)
  set(compile_memory_gates
    CompileMemory.TheWorstValidTreeFitsTheCheckModesLimit
    CompileMemory.TheStringsTreeFitsTheCheckModesLimit
    CompileMemory.TheStringChannelsTreeFitsTheStartBudget
    CompileMemory.TheConvertingStringChannelsTreeFitsTheStartBudget
    CompileMemory.TheHealthTreeFitsTheCheckModesLimit
    CompileMemory.TheOutputDenseTreeFitsTheCheckModesLimit
    GenerationChangeMemory.TheWorstTreeToTheWorstTreeAddsNoMemory
    GenerationChangeMemory.TheConvertingTreeToTheConvertingTreeAddsNoMemory
    GenerationChangeMemory.FiveChangesOfTheConvertingTreeAddNothingAfterTheFirst
    GenerationChangeMemory.ThirtyChangesOfTheConvertingTreeUnderTheDeployedEnvironmentSettle
    GenerationChangeMemory.TheHeapProbeAnswersEverySignalDuringAChange
    GenerationChangeMemory.AWorstTreeChangeWithASmallBlockPinnedAtAttachAddsNoMemory
    GenerationChangeMemory.TheStringsTreeToTheStringsTreeAddsNoMemory
    GenerationChangeMemory.TheStringChannelsTreeToItselfAddsNoMemory
    GenerationChangeMemory.FiveChangesOfTheStringChannelsTreeWithOneArenaAddNothingAfterTheFirst
    ReloadMemory.TheBoundKeepsALiveReloadOfEveryShapeWithinTheBudget
    ReloadMemory.TheWorstShapeJustUnderTheBoundReloadsLiveWithinTheBudget
    ReloadMemory.TheConvertingTreeJustUnderTheBoundReloadsLiveWithinTheBudget
    ReloadMemory.TheWorstTreeReloadsThroughTheDetachWithinTheBudget
    ReloadMemory.AnEnableFallbackUnderTheBoundIsWithinTheBudget)
  # Perf share 3 (D-303): its gates take about 384 s, as much as every
  # other test of share 2 together.
  scada_add_test(scada-driver-compile-memory-perf-test KIND perf
    PERF_SHARE 3
    GATES ${compile_memory_gates}
    EXCLUDE ${worst_settle_gate}
    SOURCES
      compile_memory_perf_test.cpp
      loopback.cpp
      sim_transport.cpp
      test_protocol.cpp
      test_protocol_configure.cpp
    DEPENDS scada::driver scada::test-support scada::service scada::tag
      scada::tagd scada::confchild
    # The start is measured attached to a real generation (8a-3b); the
    # check mode as the real child of stage 7 (8a-4).
    ENVIRONMENT "SCADA_TAGD_COMMAND=${memory_tagd_command}"
      "SCADA_DRV_TEST_COMMAND=$<TARGET_FILE:scada-drv-test>"
      "SCADA_DRV_TEST_COUNTED_COMMAND=$<TARGET_FILE:scada-drv-test-counted>")
  add_dependencies(scada-driver-compile-memory-perf-test scada-tagd
    scada-drv-test scada-drv-test-counted)
  target_include_directories(scada-driver-compile-memory-perf-test PRIVATE
    ${PROJECT_SOURCE_DIR}/tests/integration
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/src)
  # The real check child takes the host lock of the check user, as every
  # test that starts one does (the review of PR 260): run alone, it never
  # times out on the lock.
  list(TRANSFORM compile_memory_gates
    PREPEND "scada-driver-compile-memory-perf-test."
    OUTPUT_VARIABLE compile_memory_gate_tests)
  # And a limit per gate (#426, the systems review of PR 428): 240 s, about
  # 3.8 times the longest gate (63 s on ARM64), room for the 2.8 times slow
  # runner of PR 424. The kind's 600 s was the whole binary's limit; given
  # to each gate it would let one grow tenfold unseen.
  set_tests_properties(${compile_memory_gate_tests}
    scada-driver-compile-memory-perf-test.others
    PROPERTIES RESOURCE_LOCK scada-check-user TIMEOUT 240)
  # The one-arena gate runs the driver with the environment of its unit's
  # drop-in (D-263, D-268), read from the file.
  target_compile_definitions(scada-driver-compile-memory-perf-test PRIVATE
    "SCADA_DRIVER_ENVIRONMENT_DROPIN=\"${PROJECT_SOURCE_DIR}/deploy/systemd/scada-drv-.service.d/environment.conf\"")
  # The generation-change and reload gates again, against the real Modbus
  # driver and its counted build (D-257): the same trees with a channel
  # `host`, the same limits. One CTest test each, as the strings trees take
  # minutes. Not here: the reload bound's derivation (the reference tree and
  # a scada-drv-test option) and the pinned-block hook of scada-drv-test.
  set(modbus_memory_gates
    GenerationChangeMemory.TheWorstTreeToTheWorstTreeAddsNoMemory
    GenerationChangeMemory.TheConvertingTreeToTheConvertingTreeAddsNoMemory
    GenerationChangeMemory.FiveChangesOfTheConvertingTreeAddNothingAfterTheFirst
    GenerationChangeMemory.TheStringsTreeToTheStringsTreeAddsNoMemory
    GenerationChangeMemory.TheStringChannelsTreeToItselfAddsNoMemory
    GenerationChangeMemory.FiveChangesOfTheStringChannelsTreeWithOneArenaAddNothingAfterTheFirst
    GenerationChangeMemory.ThirtyChangesOfTheConvertingTreeUnderTheDeployedEnvironmentSettle
    GenerationChangeMemory.TheHeapProbeAnswersEverySignalDuringAChange
    ReloadMemory.TheWorstShapeJustUnderTheBoundReloadsLiveWithinTheBudget
    ReloadMemory.TheConvertingTreeJustUnderTheBoundReloadsLiveWithinTheBudget
    ReloadMemory.TheWorstTreeReloadsThroughTheDetachWithinTheBudget
    ReloadMemory.AnEnableFallbackUnderTheBoundIsWithinTheBudget)
  foreach(gate IN LISTS modbus_memory_gates)
    set(gate_test "scada-drv-modbus-memory-perf-test.${gate}")
    add_test(NAME ${gate_test}
      COMMAND scada-driver-compile-memory-perf-test --gtest_filter=${gate})
    # Fails, too, if its name matches no case (#426). 120 s, the floor of
    # D-270's rule (#505): at most 30.8 s on either runner but for the two
    # below.
    set_tests_properties(${gate_test} PROPERTIES
      LABELS perf
      TIMEOUT 120
      FAIL_REGULAR_EXPRESSION "${SCADA_NO_TEST_RUN}"
      RESOURCE_LOCK scada-check-user
      ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};SCADA_TAGD_COMMAND=${memory_tagd_command};SCADA_MEMORY_DRIVER_PROCESS=drv-modbus;SCADA_DRV_TEST_COMMAND=$<TARGET_FILE:scada-drv-modbus>;SCADA_DRV_TEST_COUNTED_COMMAND=$<TARGET_FILE:scada-drv-modbus-counted>")
  endforeach()
  # Registered by hand, so each needs its perf share (D-270): share 2, which
  # builds the memory test already, with the drivers they run. The drivers
  # hang on the share, not on the test executable, so that share 3, which
  # runs the executable against scada-drv-test only, does not build them
  # (D-303).
  # At most 106.9 s and 69.2 s, both on x86-64: 270 s and 180 s, 2.5 and
  # 2.6 times.
  set_tests_properties(
    scada-drv-modbus-memory-perf-test.GenerationChangeMemory.FiveChangesOfTheStringChannelsTreeWithOneArenaAddNothingAfterTheFirst
    PROPERTIES TIMEOUT 270)
  set_tests_properties(
    scada-drv-modbus-memory-perf-test.GenerationChangeMemory.ThirtyChangesOfTheConvertingTreeUnderTheDeployedEnvironmentSettle
    PROPERTIES TIMEOUT 180)
  list(TRANSFORM modbus_memory_gates PREPEND "scada-drv-modbus-memory-perf-test."
    OUTPUT_VARIABLE modbus_memory_gate_tests)
  scada_perf_share(SHARE 2
    TARGETS scada-driver-compile-memory-perf-test scada-tagd scada-drv-modbus
      scada-drv-modbus-counted
    TESTS ${modbus_memory_gate_tests})
  # The worst tree's settle gate under the deployed environment (#365,
  # D-282): about 190 s a driver, so its own CTest test per driver in perf
  # share 1, and left out of `scada-driver-compile-memory-perf-test.others`
  # (EXCLUDE above).
  add_test(NAME scada-drv-test-memory-settle-perf-test
    COMMAND scada-driver-compile-memory-perf-test --gtest_filter=${worst_settle_gate})
  add_test(NAME scada-drv-modbus-memory-settle-perf-test
    COMMAND scada-driver-compile-memory-perf-test --gtest_filter=${worst_settle_gate})
  # Limits (D-270's rule, #505), from the longest time on either runner,
  # both on x86-64: 215.1 s for scada-drv-test and 221.7 s for
  # scada-drv-modbus, 540 s each (2.5 and 2.4 times).
  set_tests_properties(scada-drv-test-memory-settle-perf-test
    scada-drv-modbus-memory-settle-perf-test PROPERTIES
    LABELS perf
    FAIL_REGULAR_EXPRESSION "${SCADA_NO_TEST_RUN}"
    RESOURCE_LOCK scada-check-user)
  set_tests_properties(scada-drv-test-memory-settle-perf-test
    scada-drv-modbus-memory-settle-perf-test PROPERTIES TIMEOUT 540)
  set_tests_properties(scada-drv-test-memory-settle-perf-test PROPERTIES
    ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};SCADA_TAGD_COMMAND=${memory_tagd_command};SCADA_DRV_TEST_COMMAND=$<TARGET_FILE:scada-drv-test>;SCADA_DRV_TEST_COUNTED_COMMAND=$<TARGET_FILE:scada-drv-test-counted>")
  set_tests_properties(scada-drv-modbus-memory-settle-perf-test PROPERTIES
    ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};SCADA_TAGD_COMMAND=${memory_tagd_command};SCADA_MEMORY_DRIVER_PROCESS=drv-modbus;SCADA_DRV_TEST_COMMAND=$<TARGET_FILE:scada-drv-modbus>;SCADA_DRV_TEST_COUNTED_COMMAND=$<TARGET_FILE:scada-drv-modbus-counted>")
  scada_perf_share(SHARE 1
    TARGETS scada-driver-compile-memory-perf-test scada-tagd scada-drv-test
      scada-drv-test-counted scada-drv-modbus scada-drv-modbus-counted
    TESTS scada-drv-test-memory-settle-perf-test
      scada-drv-modbus-memory-settle-perf-test)
endif()

# The link test of D-185 (the review of 8a-3, Q5): a driver executable
# links the expanded file's reader of libscada-conf, never its parser, its
# validator or its expansion. scada-drv-test here, and each protocol's
# executable beside its own unit (scada-drv-modbus, D-257).
set(SCADA_DRIVER_FORBIDDEN_SYMBOLS
  "scada::conf::validate_tree|scada::conf::validate_and_expand|scada::conf::parse_yaml|scada::conf::expand_tree|scada::conf::parse_expression|scada::conf::builtin_schema_sources"
  CACHE INTERNAL "The symbols no driver executable may link (D-185)")
add_test(NAME scada-driver-link-test
  COMMAND "${CMAKE_COMMAND}" "-DSCADA_NM=${CMAKE_NM}"
    "-DSCADA_FILE=$<TARGET_FILE:scada-drv-test>"
    "-DSCADA_FORBIDDEN=${SCADA_DRIVER_FORBIDDEN_SYMBOLS}"
    -P "${PROJECT_SOURCE_DIR}/cmake/ForbidSymbols.cmake")
set_tests_properties(scada-driver-link-test PROPERTIES LABELS unit TIMEOUT 60)

# The probe of conformance test 29 (#287, D-252): the scan loop on its main
# thread, traced by scada-driver-scan-trace-integration-test. Native builds
# without a sanitizer only, as the tracer needs.
if(NOT SCADA_SANITIZER AND NOT CMAKE_CROSSCOMPILING)
  add_executable(scada-driver-scan-trace-probe
    scan_trace_probe_main.cpp
    test_hal.cpp
    test_protocol.cpp
    test_protocol_configure.cpp)
  target_link_libraries(scada-driver-scan-trace-probe PRIVATE
    scada::driver scada::test-support GTest::gtest)
  target_include_directories(scada-driver-scan-trace-probe PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/src)
  scada_target_defaults(scada-driver-scan-trace-probe)
endif()
