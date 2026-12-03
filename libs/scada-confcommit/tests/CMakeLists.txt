scada_add_test(scada-confcommit-unit-test
  KIND unit
  SOURCES
    commit_test.cpp
    observe_test.cpp
    prepared_test.cpp
    refused_test.cpp
    boot_switch_test.cpp
    reconcile_test.cpp
    recover_test.cpp
  DEPENDS scada::confcommit scada::test-support)

# The power-cut sweeps, each its own test so that each stays well within
# the unit tests' time limit under emulation.
scada_add_test(scada-confcommit-power-cut-test
  KIND unit
  SOURCES power_cut_test.cpp
  DEPENDS scada::confcommit scada::test-support)

scada_add_test(scada-confcommit-prepared-power-cut-test
  KIND unit
  SOURCES prepared_power_cut_test.cpp
  DEPENDS scada::confcommit scada::test-support)

scada_add_test(scada-confcommit-boot-switch-power-cut-test
  KIND unit
  SOURCES boot_switch_power_cut_test.cpp
  DEPENDS scada::confcommit scada::test-support)

scada_add_test(scada-confcommit-rotation-test
  KIND unit
  SOURCES rotation_test.cpp
  DEPENDS scada::confcommit scada::test-support)

# Needs root to give an entry another owner: sudo ctest --preset root.
scada_add_test(scada-confcommit-root-test
  KIND integration
  SOURCES prepared_root_test.cpp
  DEPENDS scada::confcommit scada::test-support)
set_tests_properties(scada-confcommit-root-test PROPERTIES LABELS root)

# The sweeps are bound by fsync: a few seconds alone, but far more on a busy
# disk, so they are integration tests with a long timeout (the review of
# PR 257).
set_tests_properties(scada-confcommit-power-cut-test
  scada-confcommit-prepared-power-cut-test scada-confcommit-rotation-test
  scada-confcommit-boot-switch-power-cut-test
  PROPERTIES TIMEOUT 600 LABELS integration)
