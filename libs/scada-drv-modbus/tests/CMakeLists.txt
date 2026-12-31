# The conformance index (conformance.md) against DI 15 and the sources, by
# the framework's checker (D-231; #105, slice e-2a-1).
add_test(NAME scada-drv-modbus-conformance-index
  COMMAND ${CMAKE_COMMAND}
    "-DCONTRACT=${PROJECT_SOURCE_DIR}/docs/contracts/driver-interface.md"
    "-DINDEX=${CMAKE_CURRENT_SOURCE_DIR}/../conformance.md"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DINDEX_NAME=Modbus"
    -P "${PROJECT_SOURCE_DIR}/libs/scada-driver/tests/conformance_index_check.cmake")
set_tests_properties(scada-drv-modbus-conformance-index PROPERTIES
  LABELS unit TIMEOUT 60)

scada_add_test(scada-drv-modbus-unit-test KIND unit
  SOURCES
    addresses_test.cpp
    configure_test.cpp
    corpus_test.cpp
    frame_test.cpp
    golden_test.cpp
    process_test.cpp
    protocol_test.cpp
    rtu_frame_test.cpp
    write_test.cpp
  DEPENDS scada::drv-modbus scada::driver scada::conf)
# The framework's compile fixture (`compile_fixture.h`) reads YAML into an
# expanded file.
target_include_directories(scada-drv-modbus-unit-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
target_compile_definitions(scada-drv-modbus-unit-test PRIVATE
  "SCADA_CONF_CORPUS_DIR=\"${PROJECT_SOURCE_DIR}/libs/scada-conf/tests/corpus\"")
target_compile_definitions(scada-drv-modbus-unit-test PRIVATE
  "SCADA_CONF_SCHEMAS_DIR=\"${PROJECT_SOURCE_DIR}/libs/scada-conf/schemas\"")
target_compile_definitions(scada-drv-modbus-unit-test PRIVATE
  "SCADA_DRIVER_VECTORS=\"${PROJECT_SOURCE_DIR}/libs/scada-driver/tests/golden/driver-vectors.txt\"")

# Stage 5 of scada-conf against the framework's compile on the value type
# of an enumeration and a double point: refused by both or by neither
# (c21.2, D-393).
scada_add_test(scada-drv-modbus-code-parity-test KIND unit
  SOURCES code_parity_test.cpp
  DEPENDS scada::drv-modbus scada::driver scada::conf scada::test-support)
target_include_directories(scada-drv-modbus-code-parity-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)

# The tag set of scada-conf against the framework's compile: every raw
# type's derived tag type is the same in both (c21.9 P4, D-398).
scada_add_test(scada-drv-modbus-tag-type-parity-test KIND unit
  SOURCES tag_type_parity_test.cpp
  DEPENDS scada::drv-modbus scada::driver scada::conf scada::test-support)

# Stage 5 of scada-conf against the framework's compile on the value type
# of every raw type: refused by both or by neither (c21.9, D-396).
scada_add_test(scada-drv-modbus-value-type-parity-test KIND unit
  SOURCES value_type_parity_test.cpp
  DEPENDS scada::drv-modbus scada::driver scada::conf scada::test-support)
target_include_directories(scada-drv-modbus-value-type-parity-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)

# Stage 5 of scada-conf against the Modbus configure on every raw type's
# `field`: a field is refused by both or by neither (c21.8, D-394).
scada_add_test(scada-drv-modbus-field-parity-test KIND unit
  SOURCES field_parity_test.cpp
  DEPENDS scada::drv-modbus scada::driver scada::conf scada::test-support)
target_include_directories(scada-drv-modbus-field-parity-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)

# Stage 5 of scada-conf against the framework's planner on random devices:
# a read of a `no_read` range is refused by both or by neither (c43.2,
# D-374). A test of its own; under the sanitizers it runs fewer devices of
# the same seed.
scada_add_test(scada-drv-modbus-no-read-parity-test KIND unit
  SOURCES no_read_parity_test.cpp
  DEPENDS scada::drv-modbus scada::driver scada::conf scada::test-support)
target_include_directories(scada-drv-modbus-no-read-parity-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
if(NOT SCADA_SANITIZER STREQUAL "")
  target_compile_definitions(scada-drv-modbus-no-read-parity-test PRIVATE
    SCADA_TEST_SANITIZER)
endif()

# The plan's refusals at validation (the check mode of stage 7) and at the
# start give the same diagnostics, CF-650 for points one request cannot
# read (#136 D-6, D-384). A test of its own; fewer devices of the same seed
# under the sanitizers.
scada_add_test(scada-drv-modbus-plan-refusal-parity-test KIND unit
  SOURCES plan_refusal_parity_test.cpp
  DEPENDS scada::drv-modbus scada::driver scada::conf scada::test-support)
target_include_directories(scada-drv-modbus-plan-refusal-parity-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
if(NOT SCADA_SANITIZER STREQUAL "")
  target_compile_definitions(scada-drv-modbus-plan-refusal-parity-test PRIVATE
    SCADA_TEST_SANITIZER)
endif()

# `configure` and `plan` take no large block from the heap (D-240, D-242):
# a program of its own, which replaces the global allocator to count. Not
# in the sanitizer builds, whose runtime replaces operator new itself.
if(NOT SCADA_SANITIZER)
  scada_add_test(scada-drv-modbus-alloc-test KIND unit
    SOURCES alloc_test.cpp
    DEPENDS scada::drv-modbus scada::driver scada::conf)
  target_include_directories(scada-drv-modbus-alloc-test PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
endif()

# A channel engine running the Modbus protocol allocates nothing over
# 10,000 rounds of every answer a read can get (DI 2.5, conformance test 3
# for Modbus; #105, slice e-2a-2b-2): counted as the framework's
# scada-driver-alloc-test counts, the C library's allocator and every
# mapping included (D-236, D-240). Not in the sanitizer builds.
if(NOT SCADA_SANITIZER)
  scada_add_test(scada-drv-modbus-engine-alloc-test KIND unit
    SOURCES engine_alloc_test.cpp
    DEPENDS scada::drv-modbus scada::driver scada::conf)
  target_include_directories(scada-drv-modbus-engine-alloc-test PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
  target_link_options(scada-drv-modbus-engine-alloc-test PRIVATE
    "LINKER:--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=mmap")
endif()

# scada-drv-modbus with a counting operator new (D-240): the memory gate's
# guard that the large containers stay off the heap, for the real Modbus
# driver (D-257), and the heap probe of the deployed settle gate (#485,
# D-282). A test program; not in the sanitizer builds.
if(NOT SCADA_SANITIZER)
  add_executable(scada-drv-modbus-counted drv_modbus_counted_main.cpp)
  target_link_libraries(scada-drv-modbus-counted PRIVATE scada::drv-modbus
    scada-counting-allocator scada-heap-probe)
  scada_target_defaults(scada-drv-modbus-counted)
  # A link test only: the program links the counting allocator and prints
  # its line. `--help` returns before the Driver runs, so nothing is
  # counted; the memory gate's runs count a real start and generation
  # changes (the C++ review of PR 348).
  add_test(NAME scada-drv-modbus-counted-link-test
    COMMAND scada-drv-modbus-counted --help)
  set_tests_properties(scada-drv-modbus-counted-link-test PROPERTIES
    LABELS unit
    TIMEOUT 60
    PASS_REGULAR_EXPRESSION "scada-drv-modbus-counted: large allocations 0, largest 0")
endif()
