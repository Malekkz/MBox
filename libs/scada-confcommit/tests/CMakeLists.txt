scada_add_test(scada-confcommit-unit-test
  KIND unit
  SOURCES
    commit_test.cpp
    power_cut_test.cpp
    reconcile_test.cpp
    recover_test.cpp
  DEPENDS scada::confcommit scada::test-support)
