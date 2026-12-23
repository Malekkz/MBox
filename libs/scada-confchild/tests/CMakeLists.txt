# The user lookup and the choice of a test build, with a fake database.
scada_add_test(scada-confchild-unit-test KIND unit
  SOURCES check_user_test.cpp
  DEPENDS scada::confchild)

# The test child: reports what it was given, or misbehaves. Not installed.
add_executable(scada-confchild-probe probe/probe_main.cpp)
scada_target_defaults(scada-confchild-probe)
# The sanitizer runtimes cannot run in a child under 13.1's limits:
# ThreadSanitizer's creates a file in /tmp as a process starts, which
# RLIMIT_FSIZE 0 ends with SIGXFSZ, and LeakSanitizer starts a tracer
# process at exit, which RLIMIT_NPROC 1 refuses. The probe links nothing
# else and has no threads, so in a sanitizer build it is built without them
# (D-202); the library in the test process keeps them.
if(NOT SCADA_SANITIZER STREQUAL "")
  target_compile_options(scada-confchild-probe PRIVATE -fno-sanitize=all)
  target_link_options(scada-confchild-probe PRIVATE -fno-sanitize=all)
  # A test that fails if the probe ever links a sanitizer runtime, which
  # could not run under the limits above (#523, D-343). Undefined symbols
  # count too, since a shared runtime is only referenced.
  add_test(NAME scada-confchild-probe-no-sanitizer-test
    COMMAND "${CMAKE_COMMAND}" "-DSCADA_NM=${CMAKE_NM}"
      "-DSCADA_FILE=$<TARGET_FILE:scada-confchild-probe>"
      "-DSCADA_FORBIDDEN=${SCADA_SANITIZER_RUNTIME_SYMBOLS}"
      -DSCADA_UNDEFINED_TOO=ON "-DSCADA_READELF=${CMAKE_READELF}"
      -P "${PROJECT_SOURCE_DIR}/cmake/ForbidSymbols.cmake")
  set_tests_properties(scada-confchild-probe-no-sanitizer-test
    PROPERTIES LABELS unit TIMEOUT 60)
endif()
set(probe_command ${CMAKE_CROSSCOMPILING_EMULATOR}
  "$<TARGET_FILE:scada-confchild-probe>")
list(JOIN probe_command "|" probe_command)

# Real children: as the caller in a test build when the test is not root,
# as uid and gid 65534 when it is.
scada_add_test(scada-confchild-test KIND integration
  SOURCES child_test.cpp
  DEPENDS scada::confchild
  ENVIRONMENT "SCADA_CONFCHILD_PROBE_COMMAND=${probe_command}")
add_dependencies(scada-confchild-test scada-confchild-probe)
# No data limit is checked where none can hold: a sanitizer's shadow memory
# is refused by one (13.1), and qemu-user does not apply a guest's
# RLIMIT_DATA (a cross build's tests; native ARM64 runs them).
if(NOT SCADA_SANITIZER STREQUAL "" OR CMAKE_CROSSCOMPILING_EMULATOR)
  target_compile_definitions(scada-confchild-test PRIVATE
    SCADA_CONFCHILD_NO_DATA_LIMIT)
endif()

# The drop itself, to uid and gid 65534: sudo ctest --preset root.
scada_add_test(scada-confchild-root-test KIND integration
  SOURCES child_root_test.cpp
  DEPENDS scada::confchild
  ENVIRONMENT "SCADA_CONFCHILD_PROBE_COMMAND=${probe_command}")
set_tests_properties(scada-confchild-root-test PROPERTIES LABELS root)
add_dependencies(scada-confchild-root-test scada-confchild-probe)

# Where no data limit is allowed at all (13.1): the sanitizer builds.
if(NOT SCADA_SANITIZER STREQUAL "")
  target_compile_definitions(scada-confchild-test PRIVATE
    SCADA_CONFCHILD_TEST_SANITIZER)
  target_compile_definitions(scada-confchild-root-test PRIVATE
    SCADA_CONFCHILD_TEST_SANITIZER)
endif()
# The internal header with run_child_with_faults.
target_include_directories(scada-confchild-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_include_directories(scada-confchild-root-test PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# Run as root, these tests drop their children to one user, and RLIMIT_NPROC
# 1 refuses a second child of that user at once across processes: they and
# libscada-conf's stage-7 tests never run in parallel (ctest -j).
set_tests_properties(scada-confchild-test scada-confchild-root-test
  PROPERTIES RESOURCE_LOCK scada-check-user)
