scada_add_test(scada-conf-unit-test KIND unit
  SOURCES
    config_eval_test.cpp
    defaults_test.cpp
    diagnostic_test.cpp
    expand_test.cpp
    merged_points_test.cpp
    point_rules_test.cpp
    channel_rules_test.cpp
    check_output_test.cpp
    check_run_test.cpp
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
    scaling_vectors_test.cpp
    runtime_expressions_test.cpp
    tag_names_test.cpp
    tag_rules_test.cpp
    tag_names_prefix_test.cpp
    schema_examples_test.cpp
    schema_test.cpp
    tree_scan_test.cpp
    tag_set_names_test.cpp
    validation_stream_test.cpp
    validation_child_test.cpp
    yaml_test.cpp
  DEPENDS scada::conf scada::test-support
  # Their own processes, each within the unit timeout: in the tsan build
  # the whole binary passed its 60 s (PR 250); these two take 19 s and 5 s.
  SUITES TreeScan ValidationStream
  # The rest, 679 tests in 40 suites, came to 52 to 55 s of its 60 s under
  # tsan on a 4-processor x86-64 machine (#496), with no suite above 6.5 s:
  # in two parts of about 26 s each, split by the suites' measured times.
  OTHERS_FIRST
    ChannelRules CheckRun CheckValue ChecksFromFiles Diagnostic
    ExecutableBuild Expand Expression MergedPoints Names Read References
    RunTimeExpressions RunTimeTypes Schema TagNames TaskRules
    ValidationReport)
# Stage 6, the tag set (#101): trees of more than 1,000 tasks and channels
# of 1,000 tags, so an executable of its own with its own time limit; under
# the thread sanitizer they took the unit tests above past theirs.
# Under the thread sanitizer the whole executable came to 45 to 51 s of its
# 60 s (#496), so its two slowest suites are tests of their own. Measured
# under tsan on x86-64, each as its own process: TagSetBuilder (43 tests)
# 21 to 23 s, ExpandedFiles (28) 15 to 16 s, the others (72) 12 to 13 s.
scada_add_test(scada-conf-tag-set-test KIND unit
  SOURCES
    config_id_test.cpp
    expanded_config_test.cpp
    tag_set_builder_test.cpp
    short_names_test.cpp
  DEPENDS scada::conf scada::test-support
  SUITES TagSetBuilder ExpandedFiles)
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
# The expression parser against its copy from before #253 (D-296), over the
# fuzz corpus, the conformance corpus, the gate trees' expressions and
# generated texts. Delete it with ../reference when the grammar of 5.6 next
# changes.
scada_add_test(scada-conf-expression-differential-test KIND unit
  SOURCES expression_differential_test.cpp
  DEPENDS scada::conf scada::conf-expression-reference scada::test-support)
target_compile_definitions(scada-conf-expression-differential-test PRIVATE
  "SCADA_CONF_EXPRESSION_FUZZ_CORPUS=\"${CMAKE_CURRENT_SOURCE_DIR}/../fuzz/corpus/expression_fuzz\""
  "SCADA_CONF_CORPUS_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/corpus\""
  "SCADA_CONF_CORPUS_BROKEN_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/corpus_broken\"")
# The name-pattern matcher against its copy from before #446 (D-326): the
# same answer and step count over the fuzz corpus, the gate trees' pattern
# shapes, edge cases and generated pairs. Delete it with
# ../reference/src/name_pattern_reference.cpp.
scada_add_test(scada-conf-name-pattern-differential-test KIND unit
  SOURCES name_pattern_differential_test.cpp
  DEPENDS scada::conf scada::conf-name-pattern-reference)
target_compile_definitions(scada-conf-name-pattern-differential-test PRIVATE
  "SCADA_CONF_NAME_PATTERN_FUZZ_CORPUS=\"${CMAKE_CURRENT_SOURCE_DIR}/../fuzz/corpus/name_pattern_differential_fuzz\"")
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
# The whole chain at 65,536 points in one test: every build but the
# ThreadSanitizer one, where it took about 40 s of its 60 s (#342, D-267)
# and the three parts below cover the same code at the limit.
if(NOT SCADA_SANITIZER STREQUAL "thread")
  scada_add_test(scada-conf-limits-test KIND unit
    SOURCES limits_test.cpp
    DEPENDS scada::conf scada::test-support)
endif()
# The same limit in three parts (#342, D-267), each with stages 1 to 4 and:
# stage 5's merged-point checks; stage 5's other rules; stages 6 and 7.
# Together the whole chain at 65,536 points, each well inside its time
# limit under ThreadSanitizer, where the whole chain in one test took about
# 40 s of its 60 s. They run in every build.
foreach(part merged rules stages67)
  scada_add_test(scada-conf-limits-${part}-test KIND unit
    SOURCES limits_${part}_test.cpp
    DEPENDS scada::conf scada::test-support)
  # validate_internal.h: the test-only TestSkips.
  target_include_directories(scada-conf-limits-${part}-test
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
endforeach()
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

# The driver framework's shared golden vectors (driver interface contract
# 5.1), whose `write` lines survives_scaling must agree with (the committee
# on the 8a-2c plan; D-185).
target_compile_definitions(scada-conf-unit-test PRIVATE
  "SCADA_SHARED_DRIVER_VECTORS=\"${PROJECT_SOURCE_DIR}/libs/scada-driver/tests/golden/driver-vectors.txt\"")

# Which data limit the build sets for a check child (D-203), for
# check_run_test.
if(NOT SCADA_SANITIZER STREQUAL "")
  target_compile_definitions(scada-conf-unit-test PRIVATE SCADA_TEST_SANITIZER)
endif()

# A protocol check mode for the tests of stage 7 (13.1). Not installed. In
# a sanitizer build no sanitized program runs as a check child (13.1, the
# lead's ruling on #102): ThreadSanitizer's runtime writes a file as a
# process starts (RLIMIT_FSIZE) and LeakSanitizer's starts a process at
# exit (RLIMIT_NPROC 1). There the checker is built, without
# instrumentation, from the few sources of the loader and the line writer
# it uses, as the libraries it would link are instrumented (D-203).
if(SCADA_SANITIZER STREQUAL "")
  add_executable(scada-conf-test-checker checker/test_checker_main.cpp)
  target_link_libraries(scada-conf-test-checker PRIVATE scada::conf)
else()
  set(conf_src "${CMAKE_CURRENT_SOURCE_DIR}/../src")
  set(common_src "${PROJECT_SOURCE_DIR}/libs/scada-common/src")
  add_executable(scada-conf-test-checker
    checker/test_checker_main.cpp
    "${conf_src}/check_output.cpp"
    "${conf_src}/diagnostic.cpp"
    "${conf_src}/expanded_config.cpp"
    "${conf_src}/names.cpp"
    "${conf_src}/node.cpp"
    "${conf_src}/path_class.cpp"
    "${conf_src}/scalar.cpp"
    "${conf_src}/utf8.cpp"
    "${common_src}/fd.cpp"
    "${common_src}/json_strings.cpp"
    "${common_src}/large_allocator.cpp"
    "${common_src}/panic.cpp"
    "${common_src}/sha256.cpp"
    "${common_src}/status.cpp")
  target_include_directories(scada-conf-test-checker PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../include"
    "${conf_src}"
    "${PROJECT_SOURCE_DIR}/libs/scada-common/include"
    "${PROJECT_SOURCE_DIR}/libs/scada-tag/include"
    "${PROJECT_SOURCE_DIR}/libs/scada-confchild/include")
  target_compile_definitions(scada-conf-test-checker PRIVATE
    "SCADA_CONF_VERSION=\"${PROJECT_VERSION}\"")
  target_compile_options(scada-conf-test-checker PRIVATE -fno-sanitize=all)
  target_link_options(scada-conf-test-checker PRIVATE -fno-sanitize=all)
  # The stage-7 tests tell a refusal from a sanitizer's abort only because
  # the checker has no sanitizer runtime (both end with status 1): a test
  # that fails if it ever links one (#523, D-343). Undefined symbols count
  # too, since a shared runtime is only referenced.
  add_test(NAME scada-conf-test-checker-no-sanitizer-test
    COMMAND "${CMAKE_COMMAND}" "-DSCADA_NM=${CMAKE_NM}"
      "-DSCADA_FILE=$<TARGET_FILE:scada-conf-test-checker>"
      "-DSCADA_FORBIDDEN=${SCADA_SANITIZER_RUNTIME_SYMBOLS}"
      -DSCADA_UNDEFINED_TOO=ON "-DSCADA_READELF=${CMAKE_READELF}"
      -P "${PROJECT_SOURCE_DIR}/cmake/ForbidSymbols.cmake")
  # The same check on scada-conf, built with the sanitizer, must find the
  # runtime: otherwise the check above proves nothing.
  add_test(NAME scada-conf-no-sanitizer-check-bites-test
    COMMAND "${CMAKE_COMMAND}" "-DSCADA_NM=${CMAKE_NM}"
      "-DSCADA_FILE=$<TARGET_FILE:scada-conf>"
      "-DSCADA_FORBIDDEN=${SCADA_SANITIZER_RUNTIME_SYMBOLS}"
      -DSCADA_UNDEFINED_TOO=ON "-DSCADA_READELF=${CMAKE_READELF}"
      -P "${PROJECT_SOURCE_DIR}/cmake/ForbidSymbols.cmake")
  set_tests_properties(scada-conf-test-checker-no-sanitizer-test
    scada-conf-no-sanitizer-check-bites-test
    PROPERTIES LABELS unit TIMEOUT 60)
  set_tests_properties(scada-conf-no-sanitizer-check-bites-test PROPERTIES
    PASS_REGULAR_EXPRESSION "-- forbidden: __(asan|tsan)_\n")
endif()
scada_target_defaults(scada-conf-test-checker)

# Stage 7's check run with real children of the test checker (13.1,
# conformance test 22 without a real driver).
scada_add_test(scada-conf-check-run-test KIND integration
  SOURCES check_run_process_test.cpp
  DEPENDS scada::conf scada::test-support
  ENVIRONMENT "SCADA_CONF_TEST_CHECKER=$<TARGET_FILE:scada-conf-test-checker>")
add_dependencies(scada-conf-check-run-test scada-conf-test-checker)
if(NOT SCADA_SANITIZER STREQUAL "")
  target_compile_definitions(scada-conf-check-run-test PRIVATE
    SCADA_TEST_SANITIZER)
endif()

# The same as root (sudo ctest --preset root): the check runs as the check
# user, and a refused check user runs no checker (test 22).
scada_add_test(scada-conf-check-run-root-test KIND integration
  SOURCES check_run_root_test.cpp
  DEPENDS scada::conf scada::test-support
  ENVIRONMENT "SCADA_CONF_TEST_CHECKER=$<TARGET_FILE:scada-conf-test-checker>")
set_tests_properties(scada-conf-check-run-root-test PROPERTIES LABELS root)
add_dependencies(scada-conf-check-run-root-test scada-conf-test-checker)

# They drop children to one user, as libscada-confchild's tests do; never in
# parallel with them (RLIMIT_NPROC 1, D-202).
set_tests_properties(scada-conf-check-run-test scada-conf-check-run-root-test
  PROPERTIES RESOURCE_LOCK scada-check-user)

# The real `scada-conf --validate-child` under the sanitizers, started by
# the test itself and not through libscada-confchild, so without 13.1's
# limits, which the sanitizer runtimes cannot run under (#523, D-343). It
# covers main(), the stream on a real pipe and the sanitizer's checks at
# exit. The other builds compile it but do not register it, so that the
# check lints it.
if(SCADA_SANITIZER STREQUAL "")
  add_executable(scada-conf-validation-child-sanitizer-test
    validation_child_sanitizer_test.cpp)
  target_link_libraries(scada-conf-validation-child-sanitizer-test PRIVATE
    scada::conf scada::test-support GTest::gtest_main)
  scada_target_defaults(scada-conf-validation-child-sanitizer-test)
else()
  scada_add_test(scada-conf-validation-child-sanitizer-test KIND integration
    SOURCES validation_child_sanitizer_test.cpp
    DEPENDS scada::conf scada::test-support
    ENVIRONMENT "SCADA_CONF_EXECUTABLE=$<TARGET_FILE:scada-conf>")
  add_dependencies(scada-conf-validation-child-sanitizer-test scada-conf)
endif()
# tag_set_cases.h reaches the stage 6 builder.
target_include_directories(scada-conf-validation-child-sanitizer-test
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# The validation child as a real child, `scada-conf --validate-child` (13.1;
# D-205). Not in a sanitizer build, where its code runs in-process instead
# (the review of 102c-5, Q5). As root (sudo ctest --preset root) it drops
# to nobody, so it shares the check user's lock with the tests above.
if(SCADA_SANITIZER STREQUAL "")
  scada_add_test(scada-conf-validation-child-test KIND integration
    SOURCES validation_child_process_test.cpp
    DEPENDS scada::conf scada::test-support
    ENVIRONMENT "SCADA_CONF_EXECUTABLE=$<TARGET_FILE:scada-conf>")
  # tag_set_cases.h reaches the stage 6 builder.
  target_include_directories(scada-conf-validation-child-test
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
  add_dependencies(scada-conf-validation-child-test scada-conf)
  set_tests_properties(scada-conf-validation-child-test
    PROPERTIES RESOURCE_LOCK scada-check-user)

  # The child's limits on the largest trees of 1.3, measured (Q4, D-205).
  # One process per tree: a peak is the whole process's (ru_maxrss).
  set(validation_child_trees ValidationChildMostTags
    ValidationChildOneDeviceMore ValidationChildMostText
    ValidationChildExpressionBudget ValidationChildWrittenPoints
    ValidationChildRunTimePatterns ValidationChildAppliesToPatterns
    ValidationChildHealthPatterns ValidationChildMostAcceptedText
    ValidationChildEveryBudget)
  # Perf share 1 (D-270): its worst case of every budget alone takes about
  # 5 minutes on the CI runners.
  # Limits (D-270's rule, #505), from the longest time on either runner:
  # 120 s each, the floor, for trees of at most 11.2 s; 150 s for
  # ValidationChildMostAcceptedText, 55.3 s at most (x86-64; 2.7 times);
  # 570 s for ValidationChildEveryBudget, 227.9 s at most (x86-64; 2.5
  # times), below.
  scada_add_test(scada-conf-validation-child-memory-perf-test KIND perf
    PERF_SHARE 1
    TIMEOUT 120
    SOURCES validation_child_memory_perf_test.cpp
    DEPENDS scada::conf scada::test-support
    ENVIRONMENT "SCADA_CONF_EXECUTABLE=$<TARGET_FILE:scada-conf>"
    SUITES ${validation_child_trees})
  set_tests_properties(
    scada-conf-validation-child-memory-perf-test.ValidationChildMostAcceptedText
    PROPERTIES TIMEOUT 150)
  set_tests_properties(
    scada-conf-validation-child-memory-perf-test.ValidationChildEveryBudget
    PROPERTIES TIMEOUT 570)
  target_include_directories(scada-conf-validation-child-memory-perf-test
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
  add_dependencies(scada-conf-validation-child-memory-perf-test scada-conf)
  set(validation_child_memory_tests
    scada-conf-validation-child-memory-perf-test.others)
  foreach(tree IN LISTS validation_child_trees)
    list(APPEND validation_child_memory_tests
      scada-conf-validation-child-memory-perf-test.${tree})
  endforeach()
  set_tests_properties(${validation_child_memory_tests}
    PROPERTIES RESOURCE_LOCK scada-check-user)
endif()
