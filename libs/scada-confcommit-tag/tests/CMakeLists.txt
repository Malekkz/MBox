scada_add_test(scada-confcommit-tag-test
  KIND unit
  SOURCES tag_reports_test.cpp
  DEPENDS scada::confcommit-tag scada::test-support)
target_include_directories(scada-confcommit-tag-test
  PRIVATE "${PROJECT_SOURCE_DIR}/libs/scada-confcommit/tests")
