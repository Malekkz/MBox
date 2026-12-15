scada_add_test(scada-confstore-unit-test
  KIND unit
  SOURCES
    layout_test.cpp
    lock_test.cpp
    records_test.cpp
    status_of_test.cpp
    store_test.cpp
  DEPENDS scada::confstore scada::test-support)

# Takes the store lock and waits to be killed, for the test that a dead
# holder's lock is free at once. Not installed.
add_executable(scada-confstore-lock-holder holder/lock_holder_main.cpp)
target_link_libraries(scada-confstore-lock-holder PRIVATE scada::confstore)
scada_target_defaults(scada-confstore-lock-holder)

set(holder_command ${CMAKE_CROSSCOMPILING_EMULATOR}
  "$<TARGET_FILE:scada-confstore-lock-holder>")
list(JOIN holder_command "|" holder_command)
scada_add_test(scada-confstore-lock-test KIND integration
  SOURCES lock_integration_test.cpp
  DEPENDS scada::confstore scada::test-support
  ENVIRONMENT "SCADA_CONFSTORE_LOCK_HOLDER_COMMAND=${holder_command}")
add_dependencies(scada-confstore-lock-test scada-confstore-lock-holder)

# Needs root to give the lock file another owner: sudo ctest --preset root.
scada_add_test(scada-confstore-lock-root-test KIND integration
  SOURCES lock_root_test.cpp
  DEPENDS scada::confstore scada::test-support)
# It runs a process as nobody: never at the same time as the tests whose
# children run as nobody under RLIMIT_NPROC 1 (the systems review of
# PR 250).
set_tests_properties(scada-confstore-lock-root-test PROPERTIES LABELS root
  RESOURCE_LOCK scada-check-user)
