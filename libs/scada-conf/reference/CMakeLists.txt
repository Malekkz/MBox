# TEST ONLY, not installed: the expression parser as it was before #253, for
# the differential test and fuzz target (D-296). Delete this directory in the
# pull request that next changes the grammar of configuration schemas 5.6.
scada_add_library(scada-conf-expression-reference
  SOURCES src/expression_reference.cpp
  DEPENDS scada::conf)
# utf8.h: the library's own UTF-8 decoder, as the copied parser uses it.
target_include_directories(libscada-conf-expression-reference
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
