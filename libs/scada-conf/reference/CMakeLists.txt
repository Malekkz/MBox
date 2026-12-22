# TEST ONLY, not installed: copies of library code as it was before a
# change that must give the same results, for a differential test and fuzz
# target each. Each copy has its own rule for when it is deleted.

# The expression parser as it was before #253 (D-296). Delete it in the
# pull request that next changes the grammar of configuration schemas 5.6.
scada_add_library(scada-conf-expression-reference
  SOURCES src/expression_reference.cpp
  DEPENDS scada::conf)
# utf8.h: the library's own UTF-8 decoder, as the copied parser uses it.
target_include_directories(libscada-conf-expression-reference
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# The name-pattern matcher as it was before #446 (D-326). Delete it in the
# pull request that next changes the pattern rules of configuration
# schemas 2.5 or how D-117 counts a match's steps.
scada_add_library(scada-conf-name-pattern-reference
  SOURCES src/name_pattern_reference.cpp)
