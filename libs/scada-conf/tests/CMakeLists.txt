scada_add_test(scada-conf-unit-test KIND unit
  SOURCES
    config_eval_test.cpp
    defaults_test.cpp
    diagnostic_test.cpp
    expand_test.cpp
    merged_points_test.cpp
    point_rules_test.cpp
    channel_rules_test.cpp
    output_rules_test.cpp
    output_values_test.cpp
    task_rules_test.cpp
    modbus_rules_test.cpp
    expression_test.cpp
    expression_types_test.cpp
    names_test.cpp
    node_test.cpp
    path_class_test.cpp
    read_test.cpp
    references_test.cpp
    rules_test.cpp
    scalar_test.cpp
    runtime_expressions_test.cpp
    tag_names_test.cpp
    tag_rules_test.cpp
    tag_names_prefix_test.cpp
    schema_examples_test.cpp
    schema_test.cpp
    tree_scan_test.cpp
    yaml_test.cpp
  DEPENDS scada::conf scada::test-support)
# Stage 6, the tag set (#101): trees of more than 1,000 tasks and channels
# of 1,000 tags, so an executable of its own with its own time limit; under
# the thread sanitizer they took the unit tests above past theirs.
scada_add_test(scada-conf-tag-set-test KIND unit
  SOURCES
    config_id_test.cpp
    expanded_config_test.cpp
    tag_set_builder_test.cpp
    short_names_test.cpp
  DEPENDS scada::conf scada::test-support)
# tag_set_builder.h and validate_internal.h: stage 6's internal interface.
target_include_directories(scada-conf-tag-set-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
# The conformance corpus of contract section 14, read in place: every case
# validated in full, a tree of 65,538 points among them, so it is an
# executable of its own with its own time limit (#198).
scada_add_test(scada-conf-corpus-test KIND unit
  SOURCES corpus_test.cpp
  DEPENDS scada::conf scada::test-support)
target_compile_definitions(scada-conf-corpus-test PRIVATE
  "SCADA_CONF_CORPUS_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/corpus\""
  "SCADA_CONF_CORPUS_BROKEN_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/corpus_broken\"")
# tag_set_cases.h: the fixed uid table and the text form of a tag set.
target_include_directories(scada-conf-corpus-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
# expression_types.h: the type checker, not part of the public interface.
target_include_directories(scada-conf-unit-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# The default limits of the YAML parser at their edges, a file of 8 MiB or a
# million nodes, and the cost of the schema check of typed keys: each a time
# limit of its own, apart from the unit tests above (#164).
scada_add_test(scada-conf-yaml-limits-test KIND unit
  SOURCES yaml_limits_test.cpp
  DEPENDS scada::conf scada::test-support)
scada_add_test(scada-conf-schema-limits-test KIND unit
  SOURCES schema_limits_test.cpp
  DEPENDS scada::conf scada::test-support)

# The limits of stage 4 at their edges: millions of nodes each, so each has
# a time limit of its own, apart from the unit tests above.
scada_add_test(scada-conf-limits-test KIND unit
  SOURCES limits_test.cpp
  DEPENDS scada::conf scada::test-support)
scada_add_test(scada-conf-limits-past-test KIND unit
  SOURCES limits_past_test.cpp
  DEPENDS scada::conf scada::test-support)
scada_add_test(scada-conf-checked-values-limits-test KIND unit
  SOURCES checked_values_limits_test.cpp
  DEPENDS scada::conf scada::test-support)
scada_add_test(scada-conf-tree-limits-test KIND unit
  SOURCES tree_limits_test.cpp
  DEPENDS scada::conf scada::test-support)
scada_add_test(scada-conf-expression-limits-test KIND unit
  SOURCES expression_limits_test.cpp
  DEPENDS scada::conf scada::test-support)
# The work of the run-time expressions of stage 5 at tens of thousands of
# tags and patterns (D-117), with its own time limit.
scada_add_test(scada-conf-runtime-limits-test KIND unit
  SOURCES runtime_limits_test.cpp
  DEPENDS scada::conf scada::test-support)
# The work of `applies_to` patterns for CF-311 at stage 5 (D-116, #176),
# with its own time limit, and the same at the default budget, timed.
scada_add_test(scada-conf-applies-to-limits-test KIND unit
  SOURCES applies_to_limits_test.cpp
  DEPENDS scada::conf scada::test-support)
scada_add_test(scada-conf-applies-to-limits-perf-test KIND perf
  SOURCES applies_to_limits_perf_test.cpp
  DEPENDS scada::conf scada::test-support)
# The work of the health rules' patterns of stage 5 at tens of thousands of
# points (D-120), with its own time limit.
scada_add_test(scada-conf-point-limits-test KIND unit
  SOURCES point_limits_test.cpp
  DEPENDS scada::conf scada::test-support)
# The same at the default budget, timed (D-120).
scada_add_test(scada-conf-point-limits-perf-test KIND perf
  SOURCES point_limits_perf_test.cpp
  DEPENDS scada::conf scada::test-support)
# The Modbus address checks of stage 5 on a large tree, timed (D-122).
scada_add_test(scada-conf-modbus-rules-perf-test KIND perf
  SOURCES modbus_rules_perf_test.cpp
  DEPENDS scada::conf scada::test-support)
scada_add_test(scada-conf-task-rules-perf-test KIND perf
  SOURCES task_rules_perf_test.cpp
  DEPENDS scada::conf scada::test-support)
# The loader of the expanded file at the limits of 13.3: its peak memory,
# each shape in a child process (D-192). A data limit is set in a child, so
# only in a build without a sanitizer, whose shadow memory it would refuse.
if(SCADA_SANITIZER STREQUAL "")
  scada_add_test(scada-conf-expanded-loader-memory-perf-test KIND perf
    SOURCES expanded_loader_memory_perf_test.cpp
    DEPENDS scada::conf scada::test-support)
endif()
# Validation under a data limit is RESOURCE_EXHAUSTED, not an exception
# (102c-2): each run in a child process with its own RLIMIT_DATA, so only
# without a sanitizer, as above.
if(SCADA_SANITIZER STREQUAL "")
  scada_add_test(scada-conf-validate-memory-test KIND unit
    SOURCES validate_memory_test.cpp
    DEPENDS scada::conf scada::test-support)
endif()
scada_add_test(scada-conf-task-rules-memory-perf-test KIND perf
  SOURCES task_rules_memory_perf_test.cpp
  DEPENDS scada::conf scada::test-support)
scada_add_test(scada-conf-task-rules-patterns-memory-perf-test KIND perf
  SOURCES task_rules_patterns_memory_perf_test.cpp
  DEPENDS scada::conf scada::test-support)
