scada_add_library(scada-confcommit
  SOURCES
    src/file_ops.cpp
    src/history_writer.cpp
    src/tree_io.cpp
    src/writer.cpp
  DEPENDS scada::confstore)

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
