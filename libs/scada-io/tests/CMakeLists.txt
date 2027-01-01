# The conformance index (conformance.md) against DI 15 and the sources, by
# the framework's checker (D-231; #107, acceptance box 1).
add_test(NAME scada-io-conformance-index
  COMMAND ${CMAKE_COMMAND}
    "-DCONTRACT=${PROJECT_SOURCE_DIR}/docs/contracts/driver-interface.md"
    "-DINDEX=${CMAKE_CURRENT_SOURCE_DIR}/../conformance.md"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DINDEX_NAME=scada-io"
    -P "${PROJECT_SOURCE_DIR}/libs/scada-driver/tests/conformance_index_check.cmake")
set_tests_properties(scada-io-conformance-index PROPERTIES
  LABELS unit TIMEOUT 60)

# IoHal's test-only descriptor limit (D-415; C++'s condition on PR 693): no
# source outside tests/ names limit_files_for_test but its declaration. The
# same source check as the scan runner's seam (D-410), given the name; its
# fixture tree, under this tests/ directory, must be reported.
set(seam_check "${PROJECT_SOURCE_DIR}/libs/scada-driver/tests/test_only_seam_check.cmake")
add_test(NAME scada-io-test-only-seam
  COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    -DSEAM=limit_files_for_test -P "${seam_check}")
add_test(NAME scada-io-test-only-seam-call
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/seam_fixture"
    -DSEAM=limit_files_for_test -P "${seam_check}")
set_tests_properties(scada-io-test-only-seam PROPERTIES LABELS unit TIMEOUT 60)
set_tests_properties(scada-io-test-only-seam-call PROPERTIES
  LABELS unit TIMEOUT 60
  PASS_REGULAR_EXPRESSION "is named outside tests/.*libs/seam\\.h: hal\\.limit_files_for_test\\(1\\)")

scada_add_test(scada-io-unit-test KIND unit
  SOURCES
    check_mode_test.cpp
    corpus_test.cpp
    debounce_test.cpp
    describe_test.cpp
    files_estimate_test.cpp
    hal_test.cpp
    handover_test.cpp
    iio_backend_test.cpp
    lock_watch_test.cpp
    process_test.cpp
    profile_test.cpp
    sim_command_test.cpp
    sim_hal_test.cpp
    sim_layout_test.cpp
    sim_state_test.cpp
    sim_tool_test.cpp
    tag_type_test.cpp
  DEPENDS scada::io scada::driver scada::conf scada::test-support)
# The `gpio` backend's tests, where it is built (D-345).
if(scada_io_gpio_built)
  target_sources(scada-io-unit-test PRIVATE
    gpio_backend_test.cpp gpio_handover_test.cpp gpio_kernel_test.cpp
    gpio_output_test.cpp gpio_unserved_test.cpp)
endif()
# The framework's compile fixture (`compile_fixture.h`) reads YAML into an
# expanded file; `src/` holds the simulator's test hook (simulator.h), and
# the framework's `src/` its opener, whose retries a test runs (D-411).
target_include_directories(scada-io-unit-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_compile_definitions(scada-io-unit-test PRIVATE
  "SCADA_CONF_CORPUS_DIR=\"${PROJECT_SOURCE_DIR}/libs/scada-conf/tests/corpus\"")

# Two processes on one simulator state (DI 14; D-307): the control tool run
# as its own process, and the backend in the test's.
set(io_sim_command ${CMAKE_CROSSCOMPILING_EMULATOR}
  "$<TARGET_FILE:scada-io-sim>")
list(JOIN io_sim_command "|" io_sim_command)
scada_add_test(scada-io-sim-process-test KIND integration
  SOURCES sim_process_test.cpp
  DEPENDS scada::io scada::driver scada::conf scada::test-support
  ENVIRONMENT "SCADA_IO_SIM_COMMAND=${io_sim_command}")
add_dependencies(scada-io-sim-process-test scada-io-sim)
target_include_directories(scada-io-sim-process-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
target_compile_definitions(scada-io-sim-process-test PRIVATE
  "SCADA_CONF_CORPUS_DIR=\"${PROJECT_SOURCE_DIR}/libs/scada-conf/tests/corpus\"")

# The `gpio` backend's read allocates nothing (conformance test 3 for a
# `gpio` channel; #107 slice 107-g, D-345): a program of its own, which
# replaces the global allocator to count. Not in the sanitizer builds,
# whose runtime allocates on its own.
if(scada_io_gpio_built AND NOT SCADA_SANITIZER)
  scada_add_test(scada-io-gpio-alloc-test KIND unit
    SOURCES gpio_alloc_test.cpp
    DEPENDS scada::io scada::driver scada::conf scada::test-support)
  target_include_directories(scada-io-gpio-alloc-test PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)
  target_link_options(scada-io-gpio-alloc-test PRIVATE
    "LINKER:--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=mmap")
endif()

# The `iio` backend's read allocates nothing (conformance test 3 for an
# `iio` channel; #107 slice 107-h1, D-403), counted as for `gpio` above.
if(NOT SCADA_SANITIZER)
  scada_add_test(scada-io-iio-alloc-test KIND unit
    SOURCES iio_alloc_test.cpp
    DEPENDS scada::io scada::driver scada::conf scada::test-support)
  target_include_directories(scada-io-iio-alloc-test PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)
  target_link_options(scada-io-iio-alloc-test PRIVATE
    "LINKER:--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=mmap")
endif()

# scada-io with its scan thread's allocations counted and a period of 1 ms
# compiled in: the process row of conformance test 3 (DI 2.5; D-305,
# D-312), run by scada-driver-scan-integration-test. A test executable: no
# install rule, in no install component. Not in the sanitizer builds, whose
# runtime allocates on every thread.
if(NOT SCADA_SANITIZER)
  add_executable(scada-io-counted io_counted_main.cpp fault_capture.cpp)
  target_link_libraries(scada-io-counted PRIVATE scada::io)
  scada_target_defaults(scada-io-counted)
  target_link_options(scada-io-counted PRIVATE
    "LINKER:--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=aligned_alloc,--wrap=posix_memalign,--wrap=memalign,--wrap=mmap,--wrap=clock_nanosleep,--wrap=scada_tag_notify_wake,--wrap=scada_tag_write")
endif()

# scada-io whose loads a test holds back or starves of locked memory (D-355),
# run by scada-driver-scan-integration-test. A test executable: no install
# rule, in no install component.
add_executable(scada-io-held io_held_main.cpp)
target_link_libraries(scada-io-held PRIVATE scada::io)
scada_target_defaults(scada-io-held)

# The time the loader takes at a generation change (DI 13.5, D-355), on every
# architecture. Not under a sanitizer, which would measure itself.
if(NOT SCADA_SANITIZER)
  scada_add_test(scada-io-generation-read-perf-test KIND perf
    SOURCES generation_read_perf_test.cpp
    DEPENDS scada::io scada::driver scada::conf scada::test-support)
  target_include_directories(scada-io-generation-read-perf-test PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/src)
endif()
