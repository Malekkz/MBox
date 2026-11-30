scada_add_test(scada-confstore-unit-test
  KIND unit
  SOURCES
    layout_test.cpp
    lock_test.cpp
    records_test.cpp
    store_test.cpp
  DEPENDS scada::confstore scada::test-support)
