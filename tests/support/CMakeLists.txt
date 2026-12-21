# Code shared by tests. Not installed.

# Starts real processes for integration tests, traces the system calls of
# one, talks to a line protocol on a Unix socket, makes temporary directories
# that a killed test does not leave behind, and runs a test in a network
# namespace of its own; holds the criterion for SCADA_E_BUSY of conformance
# tests 26 and 27.
scada_add_library(scada-test-support
  SOURCES src/busy_rate.cpp src/child_process.cpp src/cpu_affinity.cpp
          src/exec.cpp src/line_client.cpp src/net_namespace.cpp src/skip.cpp
          src/syscall_trace.cpp src/temp_directory.cpp
  DEPENDS scada::common scada::tag GTest::gtest)

# The criterion for SCADA_E_BUSY that conformance tests 26 and 27 share
# (decisions D-57, D-318).
scada_add_test(scada-test-support-unit-test KIND unit
  SOURCES tests/busy_rate_test.cpp
  DEPENDS scada::test-support scada::tag)

# The cleaner of TempDirectory. The library starts it by the command below:
# the emulator of a cross build, if any, then the program, elements
# separated by `|`.
add_executable(scada-test-cleaner src/cleaner_main.cpp)
scada_target_defaults(scada-test-cleaner)
set(cleaner_command ${CMAKE_CROSSCOMPILING_EMULATOR}
  "$<TARGET_FILE:scada-test-cleaner>")
list(JOIN cleaner_command "|" cleaner_command)
target_compile_definitions(libscada-test-support PRIVATE
  "SCADA_TEST_CLEANER_COMMAND=\"${cleaner_command}\"")
add_dependencies(libscada-test-support scada-test-cleaner)

# main() for fuzz targets in builds without libFuzzer; see
# scada_add_fuzz_target.
scada_add_library(scada-fuzz-replay SOURCES src/fuzz_replay_main.cpp)
