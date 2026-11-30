# The user lookup and the choice of a test build, with a fake database.
scada_add_test(scada-confchild-unit-test KIND unit
  SOURCES check_user_test.cpp
  DEPENDS scada::confchild)

# The test child: reports what it was given, or misbehaves. Not installed.
add_executable(scada-confchild-probe probe/probe_main.cpp)
scada_target_defaults(scada-confchild-probe)
# ThreadSanitizer's runtime creates a file in /tmp as a process starts, which
# RLIMIT_FSIZE 0 ends with SIGXFSZ. The probe links nothing else and has no
# threads, so in that build it is built without the runtime (D-199).
if(SCADA_SANITIZER STREQUAL "thread")
  target_compile_options(scada-confchild-probe PRIVATE -fno-sanitize=thread)
  target_link_options(scada-confchild-probe PRIVATE -fno-sanitize=thread)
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
