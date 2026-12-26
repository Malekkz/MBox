# Code shared by tests. Not installed.

# Starts real processes for integration tests, traces the system calls of
# one, talks to a line protocol on a Unix socket, makes temporary directories
# that a killed test does not leave behind, and runs a test in a network
# namespace of its own; starts threads under a given scheduling policy
# (#544); reads the kernel setting of the zero-fault tests (D-357); holds
# the criterion for SCADA_E_BUSY of conformance tests 26 and
# 27, and the tree of the 300-device test of phase 2 (#108).
scada_add_library(scada-test-support
  SOURCES src/busy_rate.cpp src/child_process.cpp src/compaction.cpp
          src/cpu_affinity.cpp
          src/exec.cpp src/line_client.cpp src/modbus_300_tree.cpp
          src/net_namespace.cpp src/remove_tree.cpp src/scheduling.cpp
          src/skip.cpp src/syscall_trace.cpp src/temp_directory.cpp
  DEPENDS scada::common scada::tag GTest::gtest)

# The criterion for SCADA_E_BUSY that conformance tests 26 and 27 share
# (decisions D-57, D-318), and the load check of the 300-device tree (#108).
scada_add_test(scada-test-support-unit-test KIND unit
  SOURCES tests/busy_rate_test.cpp tests/modbus_300_tree_test.cpp
  DEPENDS scada::test-support scada::tag)

# The tracer's own test, and the program that runs another one under it with
# its threads followed (107-c1b3). Native builds without a sanitizer only, as
# the tracer needs. No install rule.
if(NOT SCADA_SANITIZER AND NOT CMAKE_CROSSCOMPILING)
  add_executable(scada-thread-trace-probe tests/thread_trace_probe_main.cpp)
  scada_target_defaults(scada-thread-trace-probe)
  scada_add_test(scada-test-support-thread-trace-test KIND integration
    SOURCES tests/thread_trace_test.cpp
    DEPENDS scada::test-support
    ENVIRONMENT
      "SCADA_THREAD_TRACE_PROBE=$<TARGET_FILE:scada-thread-trace-probe>")
  add_dependencies(scada-test-support-thread-trace-test
    scada-thread-trace-probe)
  add_executable(scada-trace-threads src/trace_threads_main.cpp)
  target_link_libraries(scada-trace-threads PRIVATE scada::test-support)
  scada_target_defaults(scada-trace-threads)
endif()

# The cleaner of TempDirectory. The library starts it by the command below:
# the emulator of a cross build, if any, then the program, elements
# separated by `|`.
add_executable(scada-test-cleaner src/cleaner_main.cpp src/remove_tree.cpp)
scada_target_defaults(scada-test-cleaner)
# Only the header's TempDirectory::Removal: the cleaner links nothing of
# the library.
target_include_directories(scada-test-cleaner PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include)
set(cleaner_command ${CMAKE_CROSSCOMPILING_EMULATOR}
  "$<TARGET_FILE:scada-test-cleaner>")
list(JOIN cleaner_command "|" cleaner_command)
target_compile_definitions(libscada-test-support PRIVATE
  "SCADA_TEST_CLEANER_COMMAND=\"${cleaner_command}\"")
add_dependencies(libscada-test-support scada-test-cleaner)

# main() for fuzz targets in builds without libFuzzer; see
# scada_add_fuzz_target.
scada_add_library(scada-fuzz-replay SOURCES src/fuzz_replay_main.cpp)
