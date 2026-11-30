scada_add_test(scada-confcommit-unit-test
  KIND unit
  SOURCES
    commit_test.cpp
    reconcile_test.cpp
    recover_test.cpp
  DEPENDS scada::confcommit scada::test-support)

# The power-cut sweeps, each its own test so that each stays well within
# the unit tests' time limit under emulation.
scada_add_test(scada-confcommit-power-cut-test
  KIND unit
  SOURCES power_cut_test.cpp
  DEPENDS scada::confcommit scada::test-support)

scada_add_test(scada-confcommit-rotation-test
  KIND unit
  SOURCES rotation_test.cpp
  DEPENDS scada::confcommit scada::test-support)
