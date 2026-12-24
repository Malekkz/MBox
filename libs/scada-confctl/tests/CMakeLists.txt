scada_add_test(scada-confctl-unit-test
  KIND unit
  SOURCES
    caller_test.cpp
    boot_test.cpp
    commands_test.cpp
    commit_test.cpp
    diff_test.cpp
    history_test.cpp
    line_diff_test.cpp
    stage_test.cpp
  DEPENDS scada::confctl scada::test-support
  # The bounds of `config diff` hash and diff several MiB: under tsan each
  # takes 4 to 18 s, about 40 s together, so each is a test of its own
  # within the unit limit (D-299).
  GATES
    DiffCommand.AFileOfOneMebibyteIsShownWithLines
    DiffCommand.AFileOneByteOverOneMebibyteIsTooLarge
    DiffCommand.DifferenceTextOfFourMebibytesIsShown
    DiffCommand.OneByteMoreAndTheLastFileIsListedWithoutLines)
# commit_fixture.h: the file operations that stop as a power cut would.
# The time of `config diff` at its work budget, with release flags (D-299).
scada_add_test(scada-confctl-diff-perf-test KIND perf
  SOURCES diff_perf_test.cpp
  DEPENDS scada::confctl scada::test-support)
target_include_directories(scada-confctl-diff-perf-test
  PRIVATE "${PROJECT_SOURCE_DIR}/libs/scada-confcommit/tests")
# diff.h: `run_diff` on a store with a step hook, for the out-of-memory test.
target_include_directories(scada-confctl-unit-test
  PRIVATE "${PROJECT_SOURCE_DIR}/libs/scada-confcommit/tests"
          "${PROJECT_SOURCE_DIR}/libs/scada-confctl/src")
# The units of the boot oneshots, held to `boot_times()` (D-219).
target_compile_definitions(scada-confctl-unit-test PRIVATE
  "SCADA_CONFCTL_UNIT_DIR=\"${PROJECT_SOURCE_DIR}/deploy/systemd\""
  "SCADA_CONFCTL_SYSUSERS_FILE=\"${PROJECT_SOURCE_DIR}/deploy/sysusers.d/scada-processes.conf\"")

# `config validate` with real children: scada-conf's validation child and
# the test checker as each driver (13.1). Not in a sanitizer build, where
# the children's code runs in-process (D-205). As root it drops to nobody,
# so it shares the check user's lock.
if(SCADA_SANITIZER STREQUAL "")
  # The rollback's power-cut sweep runs a validation child per step: its
  # own limit (D-185).
  scada_add_test(scada-confctl-validate-test
    KIND integration
    SOURCES validate_process_test.cpp
    SUITES RollbackPowerCut EndToEndChange
    DEPENDS scada::confctl scada::confcommit-tag scada::tagd scada::service
      scada::test-support
    ENVIRONMENT
      "SCADA_CONF_EXECUTABLE=$<TARGET_FILE:scada-conf>"
      "SCADA_CONF_TEST_CHECKER=$<TARGET_FILE:scada-conf-test-checker>"
      # The real scada-tagd on the commits' store (CommitWithTagd, D-227);
      # as root it runs as a user of its own, 65533.
      "SCADA_TAGD_COMMAND=$<TARGET_FILE:scada-tagd>"
      "SCADA_TAGD_AS_USER_COMMAND=$<TARGET_FILE:scada-test-as-user>|65533|65533|$<TARGET_FILE:scada-tagd>"
      # Conformance test 21 end to end (EndToEndChange, D-266, D-293): the
      # real Modbus driver, its check mode in stage 7, polling the Modbus
      # simulator, as a user of its own, 65532, in scada-tagd's group.
      "SCADA_DRV_MODBUS_EXECUTABLE=$<TARGET_FILE:scada-drv-modbus>"
      "SCADA_DRV_AS_USER_COMMAND=$<TARGET_FILE:scada-test-as-user>|65532|65533|$<TARGET_FILE:scada-drv-modbus>"
      "SCADA_MODBUS_SIM_COMMAND=$<TARGET_FILE:scada-modbus-sim>")
  # The shared trees of libscada-conf's tests, and tag_set_builder.h they
  # reach; commit_fixture.h, the file operations that stop as a power cut
  # would.
  target_include_directories(scada-confctl-validate-test PRIVATE
    "${PROJECT_SOURCE_DIR}/libs/scada-conf/tests"
    "${PROJECT_SOURCE_DIR}/libs/scada-conf/src"
    "${PROJECT_SOURCE_DIR}/libs/scada-confcommit/tests"
    "${PROJECT_SOURCE_DIR}/tests/integration")
  # The first-start tree the package installs (13.5, D-219).
  target_compile_definitions(scada-confctl-validate-test PRIVATE
    "SCADA_CONFCTL_INITIAL_TREE_SOURCE=\"${PROJECT_SOURCE_DIR}/deploy/initial-tree\""
    "SCADA_CONFCTL_SYSUSERS_FILE=\"${PROJECT_SOURCE_DIR}/deploy/sysusers.d/scada-processes.conf\"")
  add_dependencies(scada-confctl-validate-test scada-conf
    scada-conf-test-checker scada-tagd scada-test-as-user scada-drv-modbus
    scada-modbus-sim)
  # Conformance test 21 end to end needs a uid per service (CF-1005), so
  # scada-tagd and the driver run as users of their own, and a network
  # namespace of its own for the channels' hosts (D-293): as root only
  # (sudo ctest --preset root, on both architectures; D-266). Where the
  # kernel refuses root a namespace the program exits 77 before any test
  # and is reported as skipped; a skip line in the output is never read
  # as one, so it cannot hide a failure.
  set_tests_properties(scada-confctl-validate-test.EndToEndChange
    PROPERTIES LABELS root SKIP_RETURN_CODE 77)
  set_tests_properties(scada-confctl-validate-test.RollbackPowerCut
    scada-confctl-validate-test.EndToEndChange
    scada-confctl-validate-test.others
    PROPERTIES RESOURCE_LOCK scada-check-user)
endif()

# Phase 2 acceptance, invalid configuration rejected with file and line, on
# the tree of the 300-device test (#108, slice 108-d; D-337): validate and
# commit with real children and the real Modbus driver's check in stage 7.
# Not in a sanitizer build: the real child's limits of 13.1 stop both
# runtimes (RLIMIT_NPROC 1 makes LeakSanitizer abort at exit, RLIMIT_FSIZE
# kills ThreadSanitizer with SIGXFSZ; D-337, #523). It shares the check
# user's lock.
if(SCADA_SANITIZER STREQUAL "")
  scada_add_test(scada-confctl-modbus-300-test
    KIND integration
    SOURCES modbus_300_validate_test.cpp
    DEPENDS scada::confctl scada::test-support
    ENVIRONMENT
      "SCADA_CONF_EXECUTABLE=$<TARGET_FILE:scada-conf>"
      "SCADA_DRV_MODBUS_EXECUTABLE=$<TARGET_FILE:scada-drv-modbus>")
  target_include_directories(scada-confctl-modbus-300-test PRIVATE
    "${PROJECT_SOURCE_DIR}/libs/scada-conf/tests"
    "${PROJECT_SOURCE_DIR}/libs/scada-conf/src")
  add_dependencies(scada-confctl-modbus-300-test scada-conf scada-drv-modbus)
  set_tests_properties(scada-confctl-modbus-300-test
    PROPERTIES RESOURCE_LOCK scada-check-user)
endif()

# As root (sudo ctest --preset root): the built scadactl run as nobody, and
# the group of the staged tree. Not in a sanitizer build, whose scadactl
# could not run as nobody under the sanitizer's own files.
if(SCADA_SANITIZER STREQUAL "")
  scada_add_test(scada-confctl-root-test
    KIND integration
    SOURCES root_test.cpp
    DEPENDS scada::confctl scada::test-support
    ENVIRONMENT "SCADACTL_EXECUTABLE=$<TARGET_FILE:scadactl>")
  target_include_directories(scada-confctl-root-test
    PRIVATE "${PROJECT_SOURCE_DIR}/libs/scada-confcommit/tests")
  add_dependencies(scada-confctl-root-test scadactl)
  set_tests_properties(scada-confctl-root-test PROPERTIES LABELS root)
endif()
