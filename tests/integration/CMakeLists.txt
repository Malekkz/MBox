# Integration tests: each starts real processes.

# The command that starts the executable <target>, elements separated by
# `|`. A cross build runs its programs through the emulator, and so must the
# test.
function(scada_test_command variable target)
  set(command ${CMAKE_CROSSCOMPILING_EMULATOR} "$<TARGET_FILE:${target}>")
  list(JOIN command "|" command)
  set(${variable} "${command}" PARENT_SCOPE)
endfunction()

scada_test_command(hello_command scada-hello)
scada_add_test(scada-hello-integration-test KIND integration
  SOURCES hello_integration_test.cpp
  DEPENDS scada::hello scada::service scada::test-support
  ENVIRONMENT "SCADA_HELLO_COMMAND=${hello_command}")

scada_test_command(tagd_command scada-tagd)
scada_test_command(peer_command scada-tag-test-peer)
scada_add_test(scada-tagd-integration-test KIND integration
  SOURCES tagd_integration_test.cpp
  DEPENDS scada::tagd scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_PEER_COMMAND=${peer_command}")
add_dependencies(scada-tagd-integration-test scada-tagd scada-tag-test-peer)

# Tag read and write with real processes: conformance tests 2, 3, 5 and 6 of
# the tag database contract, the part of the reader. scada-sim writes the
# load.
scada_test_command(writer_command scada-tag-test-writer)
scada_test_command(sim_command scada-sim)
# The library checks the thread of an owner (contract 13.2) only in a build
# without NDEBUG; CMake defines NDEBUG in every build type but Debug.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  set(thread_check 1)
else()
  set(thread_check 0)
endif()
scada_add_test(scada-tag-access-integration-test KIND integration
  SOURCES tag_access_integration_test.cpp
  DEPENDS scada::tag scada::tagd scada::sim scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_PEER_COMMAND=${peer_command}"
    "SCADA_TAG_WRITER_COMMAND=${writer_command}"
    "SCADA_SIM_COMMAND=${sim_command}"
    "SCADA_TAG_THREAD_CHECK=${thread_check}")
add_dependencies(scada-tag-access-integration-test
  scada-tagd scada-tag-test-peer scada-tag-test-writer scada-sim)
# Conformance test 3 at the maximum rate, with writer and readers on
# separate processors, is a CTest test of its own, so that it shows as
# skipped, not passed, on a machine with one processor (decision D-57): its
# suite ends the program with status 77 before the test runs (D-294); never
# SKIP_REGULAR_EXPRESSION, which would read a failure beside a skip as a
# skip. The test above leaves it out. A command-line filter takes precedence over
# GTEST_FILTER in the environment.
set(separate_cores_case
  "TagAccessSeparateCores.Conformance03MaximumWriteRateWithFourReaders")
get_test_property(scada-tag-access-integration-test ENVIRONMENT access_env)
add_test(NAME scada-tag-separate-cores-integration-test
  COMMAND scada-tag-access-integration-test
    "--gtest_filter=${separate_cores_case}")
set_tests_properties(scada-tag-separate-cores-integration-test PROPERTIES
  LABELS integration
  TIMEOUT 300
  ENVIRONMENT "${access_env}"
  SKIP_RETURN_CODE 77)
set_property(TEST scada-tag-access-integration-test APPEND PROPERTY
  ENVIRONMENT "GTEST_FILTER=-${separate_cores_case}")

# The change rings with real processes: conformance tests 7 (the ring), 13
# and 24.
scada_add_test(scada-tag-change-ring-integration-test KIND integration
  SOURCES change_ring_integration_test.cpp
  DEPENDS scada::tag scada::tagd scada::sim scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_PEER_COMMAND=${peer_command}"
    "SCADA_SIM_COMMAND=${sim_command}")
add_dependencies(scada-tag-change-ring-integration-test
  scada-tagd scada-tag-test-peer scada-sim)

# scada-sim itself with real processes: the tag-set command, every pattern,
# several simulator processes, the stop on a signal, and the errors.
scada_add_test(scada-sim-integration-test KIND integration
  SOURCES sim_integration_test.cpp
  DEPENDS scada::tag scada::tagd scada::sim scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_PEER_COMMAND=${peer_command}"
    "SCADA_SIM_COMMAND=${sim_command}")
add_dependencies(scada-sim-integration-test scada-tagd scada-sim)

# The reliable queues with real processes: conformance tests 16, 17 and
# 19, and one million records through one queue.
scada_test_command(queue_command scada-tag-test-queue)
scada_add_test(scada-tag-queue-integration-test KIND integration
  SOURCES queue_integration_test.cpp
  DEPENDS scada::tag scada::tagd scada::sim scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_QUEUE_COMMAND=${queue_command}"
    "SCADA_TAG_THREAD_CHECK=${thread_check}")
add_dependencies(scada-tag-queue-integration-test
  scada-tagd scada-tag-test-queue)

# Observer contexts with real processes (contract, section 11.4).
scada_add_test(scada-tag-observer-integration-test KIND integration
  SOURCES observer_integration_test.cpp
  DEPENDS scada::tag scada::tagd scada::sim scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_PEER_COMMAND=${peer_command}"
    "SCADA_SIM_COMMAND=${sim_command}")
add_dependencies(scada-tag-observer-integration-test
  scada-tagd scada-tag-test-peer scada-sim)

# scadactl against real processes (issue #19).
scada_test_command(scadactl_command scadactl)
scada_add_test(scadactl-integration-test KIND integration
  SOURCES scadactl_integration_test.cpp
  DEPENDS scada::tag scada::tagd scada::sim scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_PEER_COMMAND=${peer_command}"
    "SCADA_SIM_COMMAND=${sim_command}"
    "SCADACTL_COMMAND=${scadactl_command}")
add_dependencies(scadactl-integration-test
  scadactl scada-tagd scada-tag-test-peer scada-sim)

# Conformance test 20 from configuration (#101, D-164): scada-tagd reads
# the tag sets that the validation built from trees, with a client
# attached. The unprivileged test runs both as the user of the test; the
# root test runs them as two users through scada-test-as-user, which is not
# a CTest test and is not installed. The uid and group in its command are
# TAGD_UID and DB_GID of conf_tagd_root_integration_test.cpp.
scada_add_test(scada-conf-tagd-integration-test KIND integration
  SOURCES conf_tagd_integration_test.cpp
  DEPENDS scada::conf scada::tag scada::tagd scada::service
    scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_PEER_COMMAND=${peer_command}")
add_dependencies(scada-conf-tagd-integration-test
  scada-tagd scada-tag-test-peer)
add_executable(scada-test-as-user as_user_main.cpp)
scada_target_defaults(scada-test-as-user)
scada_test_command(as_user_command scada-test-as-user)
scada_add_test(scada-conf-tagd-users-root-test KIND integration
  SOURCES conf_tagd_root_integration_test.cpp
  DEPENDS scada::conf scada::tag scada::tagd scada::service
    scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_AS_USER_COMMAND=${as_user_command}|65534|65534|${tagd_command}"
    "SCADA_TEST_AS_USER_COMMAND=${as_user_command}"
    "SCADA_TAG_PEER_COMMAND=${peer_command}")
set_tests_properties(scada-conf-tagd-users-root-test PROPERTIES LABELS root)
add_dependencies(scada-conf-tagd-users-root-test
  scada-tagd scada-tag-test-peer scada-test-as-user)

# Who may observe, with real users (contract, sections 3.1 and 11.4). It
# must run as root to become other users, so it has the label `root`
# instead of `integration`: the presets that run unprivileged leave it out,
# and `ctest --preset root` runs it (the pipeline does so with sudo).
scada_add_test(scada-tag-observer-users-test KIND integration
  SOURCES observer_root_integration_test.cpp
  DEPENDS scada::tag)
set_tests_properties(scada-tag-observer-users-test PROPERTIES LABELS root)

# Who may post to a driver's request queue, with real users (107-c2a, D-335;
# tag database contract 3.1): the producer's user alone.
scada_add_test(scada-request-queue-users-test KIND integration
  SOURCES request_queue_root_integration_test.cpp
  DEPENDS scada::tag)
set_tests_properties(scada-request-queue-users-test PROPERTIES LABELS root)

# These two run processes as nobody (65534), the user the root tests of
# stage 7 drop their check children to under RLIMIT_NPROC 1, which counts
# every process of the user on the host: never in parallel with them
# (ctest -j; D-202, D-203).
set_tests_properties(scada-conf-tagd-users-root-test
  scada-tag-observer-users-test
  PROPERTIES RESOURCE_LOCK scada-check-user)

# Conformance test 11, second part, on a file system that is really full: a
# small tmpfs mounted in a mount namespace of the test. Mounting needs root,
# so it has the label `root`, as the test above.
scada_add_test(scada-tag-full-shm-root-test KIND integration
  SOURCES full_shm_root_integration_test.cpp
  DEPENDS scada::tag scada::tagd scada::sim scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_PEER_COMMAND=${peer_command}")
set_tests_properties(scada-tag-full-shm-root-test PROPERTIES LABELS root)
add_dependencies(scada-tag-full-shm-root-test scada-tagd scada-tag-test-peer)

# The network namespace of a test's own (D-293): unshare and the addresses
# on `lo` need root, so it has the label `root`; where the kernel refuses a
# namespace the program exits 77 before any test and is reported as
# skipped; a skip line in the output is never read as one.
scada_add_test(scada-net-namespace-root-test
  KIND integration
  SOURCES net_namespace_root_integration_test.cpp
  DEPENDS scada::common scada::test-support)
set_tests_properties(scada-net-namespace-root-test PROPERTIES
  LABELS root
  SKIP_RETURN_CODE 77)

# Conformance test 26, false trips: the reference load with real-time
# readers under SCHED_FIFO beside the owners. SCHED_FIFO needs root, so it
# has the label `root`. scada-tag-rt-reader runs the readers; it is not a
# CTest test and is not installed.
add_executable(scada-tag-rt-reader rt_reader_main.cpp)
target_link_libraries(scada-tag-rt-reader
  PRIVATE scada::tag scada::sim scada::test-support)
scada_target_defaults(scada-tag-rt-reader)
scada_test_command(rt_reader_command scada-tag-rt-reader)
# Conformance 26 is a timing test: 2,000,000 reads per second in 10 ms
# cycles beside a 500 ms real-time heartbeat timeout. Under asan-ubsan a
# reader's cycle took 7.6 to 8.3 ms of its 10 ms on average and 11 to 12 ms
# in runs of up to 46, and RLIMIT_RTTIME then ended the reader in 5 of 6
# runs (D-333). That is the build's speed, not a fault, so the test runs
# only in builds without a sanitizer, as conformance 22 does; a sanitizer
# build runs the smoke test below on the same path instead.
if(SCADA_SANITIZER STREQUAL "")
  set(scada_conformance_26_timing_build ON)
else()
  set(scada_conformance_26_timing_build OFF)
endif()
if(scada_conformance_26_timing_build)
  # busy_gate: see tests/CMakeLists.txt.
  scada_add_test(scada-tag-false-trip-root-test KIND integration
    SOURCES false_trip_root_integration_test.cpp
    DEPENDS scada::tag scada::tagd scada::sim scada::service scada::test-support
    ENVIRONMENT
      "SCADA_TAGD_COMMAND=${tagd_command}"
      "SCADA_SIM_COMMAND=${sim_command}"
      "SCADA_TAG_RT_READER_COMMAND=${rt_reader_command}"
      "SCADA_TAG_BUSY_GATE=${busy_gate}")
  set_tests_properties(scada-tag-false-trip-root-test PROPERTIES LABELS root)
  add_dependencies(scada-tag-false-trip-root-test
    scada-tagd scada-sim scada-tag-rt-reader)
  # The smoke test below is compiled here too but not registered: the check
  # lints the units of this build, and must see every source file (D-333).
  add_executable(scada-tag-rt-reader-sanitizer-smoke-test
    rt_reader_sanitizer_smoke_integration_test.cpp)
  target_link_libraries(scada-tag-rt-reader-sanitizer-smoke-test PRIVATE
    scada::tag scada::tagd scada::sim scada::service scada::test-support
    GTest::gtest_main)
  scada_target_defaults(scada-tag-rt-reader-sanitizer-smoke-test)
else()
  # The memory-safety smoke test of conformance 26's path, not conformance
  # 26 (D-333): the same processes at a quarter of the load, under
  # SCHED_OTHER, so it needs no root; no rate or timing is checked.
  scada_add_test(scada-tag-rt-reader-sanitizer-smoke-test KIND integration
    SOURCES rt_reader_sanitizer_smoke_integration_test.cpp
    DEPENDS scada::tag scada::tagd scada::sim scada::service scada::test-support
    ENVIRONMENT
      "SCADA_TAGD_COMMAND=${tagd_command}"
      "SCADA_SIM_COMMAND=${sim_command}"
      "SCADA_TAG_RT_READER_COMMAND=${rt_reader_command}")
  add_dependencies(scada-tag-rt-reader-sanitizer-smoke-test
    scada-tagd scada-sim scada-tag-rt-reader)
endif()

# Conformance test 22: the real-time safe functions make no system call and
# no allocation. The probe is traced as a child process. That shows nothing
# in a sanitizer build, whose runtime makes system calls of its own, and
# cannot work through an emulator, so the test exists only in a native
# build without a sanitizer.
if(NOT SCADA_SANITIZER AND NOT CMAKE_CROSSCOMPILING)
  scada_test_command(probe_command scada-tag-rt-probe)
  scada_add_test(scada-tag-rt-integration-test KIND integration
    SOURCES rt_safety_integration_test.cpp
    DEPENDS scada::tag scada::tagd scada::sim scada::service scada::test-support
    ENVIRONMENT
      "SCADA_TAGD_COMMAND=${tagd_command}"
      "SCADA_TAG_PEER_COMMAND=${peer_command}"
      "SCADA_TAG_RT_PROBE_COMMAND=${probe_command}"
      "SCADA_TAG_QUEUE_COMMAND=${queue_command}")
  add_dependencies(scada-tag-rt-integration-test
    scada-tagd scada-tag-test-peer scada-tag-rt-probe scada-tag-test-queue)
  # The kernel setting under which its bound of 0 page faults holds
  # (D-357): where the environment of the configure step has
  # SCADA_REQUIRE_NO_UNEVICTABLE_COMPACTION=1 (the pipeline's hosted
  # runners, which set vm.compact_unevictable_allowed to 0), the test fails
  # at once unless the setting reads 0. Read here, into the test's own
  # environment, as SCADA_REQUIRE_GPIO_SIM is.
  if("$ENV{SCADA_REQUIRE_NO_UNEVICTABLE_COMPACTION}" STREQUAL "1")
    set_property(TEST scada-tag-rt-integration-test APPEND PROPERTY
      ENVIRONMENT "SCADA_REQUIRE_NO_UNEVICTABLE_COMPACTION=1")
  endif()
endif()

# Retained values and the generation change with real processes: the
# retained-value part of conformance test 21, test 25, and SIGKILL at random
# points (issue #17; decision D-45).
scada_test_command(retainer_command scada-tag-test-retainer)
scada_test_command(hung_writer_command scada-tagd-test-hung-writer)
scada_test_command(clock_wait_command scada-tagd-test-clock-wait)
scada_test_command(failing_wait_command scada-tagd-test-failing-wait)
scada_add_test(scada-tag-retain-integration-test KIND integration
  SOURCES retain_integration_test.cpp
  DEPENDS scada::tag scada::tagd scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_RETAINER_COMMAND=${retainer_command}"
    "SCADA_TAGD_HUNG_WRITER_COMMAND=${hung_writer_command}"
    "SCADA_TAGD_HUNG_ALIVE_COMMAND=${hung_writer_command}|--hang-alive"
    "SCADA_TAGD_CLOCK_SYNCS_COMMAND=${clock_wait_command}|syncs"
    "SCADA_TAGD_CLOCK_NEVER_COMMAND=${clock_wait_command}|never"
    "SCADA_TAGD_CLOCK_SIGNAL_COMMAND=${clock_wait_command}|signal")
# retain_file.h is private to the library: the test reads the files as
# attach does.
target_include_directories(scada-tag-retain-integration-test
  PRIVATE "${PROJECT_SOURCE_DIR}/libs/scada-tag/src")
add_dependencies(scada-tag-retain-integration-test
  scada-tagd scada-tag-test-retainer scada-tagd-test-hung-writer
  scada-tagd-test-clock-wait)

# The queue part of conformance test 21: across a generation change no
# event a post accepted is lost and no request of the old generation is
# executed (issue #65; decision D-54).
scada_test_command(crosser_command scada-tag-test-crosser)
# scada-tagd on the version store (configuration schemas 13.5, D-227):
# the build from `active`, the reports, the wait for a first `active`, and
# the refusal record read with scada-conf's reader while a service's
# attach still waits (the driver's own verdict, from its private header).
scada_add_test(scada-tagd-store-integration-test KIND integration
  SOURCES tagd_store_integration_test.cpp
  DEPENDS scada::confcommit scada::confcommit-tag scada::confstore
    scada::driver scada::tag scada::tagd scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAGD_FAILING_WAIT_COMMAND=${failing_wait_command}|100")
target_include_directories(scada-tagd-store-integration-test
  PRIVATE "${PROJECT_SOURCE_DIR}/libs/scada-driver/src")
add_dependencies(scada-tagd-store-integration-test scada-tagd
  scada-tagd-test-failing-wait)

scada_add_test(scada-tag-retiring-queue-integration-test KIND integration
  SOURCES retiring_queue_integration_test.cpp
  DEPENDS scada::tag scada::tagd scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAG_CROSSER_COMMAND=${crosser_command}")
add_dependencies(scada-tag-retiring-queue-integration-test
  scada-tagd scada-tag-test-crosser)

# A killed test binary leaves no process and no directory behind (issue
# #64): the helper scada-test-killed-runner is a test binary that starts
# scada-tagd and two simulator processes and waits; the test kills it with
# SIGKILL and looks for what is left. The helper is not a CTest test.
add_executable(scada-test-killed-runner killed_runner.cpp)
target_link_libraries(scada-test-killed-runner PRIVATE
  scada::tag scada::tagd scada::sim scada::service scada::test-support
  GTest::gtest_main)
scada_target_defaults(scada-test-killed-runner)
scada_test_command(killed_runner_command scada-test-killed-runner)
scada_add_test(scada-test-cleanup-integration-test KIND integration
  SOURCES cleanup_integration_test.cpp
  DEPENDS scada::tagd scada::service scada::test-support
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_SIM_COMMAND=${sim_command}"
    "SCADA_KILLED_RUNNER_COMMAND=${killed_runner_command}")
add_dependencies(scada-test-cleanup-integration-test
  scada-tagd scada-sim scada-test-killed-runner)

# The same for a process started as another user through scada-test-as-user
# (PR 538's review): the helper changes its user, which clears the
# parent-death signal ChildProcess set, and must set it again. Root, to
# start a process as another user.
scada_add_test(scada-test-as-user-cleanup-root-test KIND integration
  SOURCES as_user_cleanup_root_integration_test.cpp
  DEPENDS scada::tagd scada::service scada::test-support
  ENVIRONMENT
    "SCADA_KILLED_RUNNER_COMMAND=${killed_runner_command}"
    "SCADA_TEST_AS_USER_COMMAND=${as_user_command}")
set_tests_properties(scada-test-as-user-cleanup-root-test PROPERTIES
  LABELS root RESOURCE_LOCK scada-check-user)
add_dependencies(scada-test-as-user-cleanup-root-test
  scada-test-killed-runner scada-test-as-user)

# The driver process through real tags (decision D-142): scada-tagd, the
# test protocol's simulator and the test protocol's driver process.
scada_test_command(tagd_command scada-tagd)
scada_test_command(drv_test_command scada-drv-test)
scada_test_command(driver_sim_command scada-driver-test-sim)
scada_add_test(scada-driver-process-integration-test KIND integration
  SOURCES driver_integration_test.cpp driver_stop_integration_test.cpp
    driver_identity_integration_test.cpp
    driver_records_integration_test.cpp
    driver_command_integration_test.cpp
    driver_store_integration_test.cpp
    tag_writer_integration_test.cpp
  DEPENDS scada::tagd scada::tag scada::service scada::test-support
    scada::driver scada::conf scada::confstore
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_DRV_TEST_COMMAND=${drv_test_command}"
    "SCADA_DRIVER_TEST_SIM_COMMAND=${driver_sim_command}"
  # One CTest test per suite: together they take 250 s of the 300 s an
  # integration test has (the committee on #233, D-185).
  SUITES DriverProcess RestoredTag SystemTags HungChannel Identity
    RefusedJournal UnitRestarts Commands KilledWithRequests TagWriterTest
    StoreStart GenerationChange LiveReload LiveReloadCommands
    AutoAcrossAReload ReferenceReload KeptConnection IdleWorker
    ReloadedStrings TagdDown)
add_dependencies(scada-driver-process-integration-test
  scada-tagd scada-drv-test scada-driver-test-sim)
# A driver that cannot map a region of another process (D-271), and one whose
# store it may not open (PERMISSION_DENIED, D-320): it runs the driver as
# another user, so it must run as root, with the label `root`
# (`sudo ctest --preset root`), and never in parallel with the other tests
# that run processes as the users 65533 and 65534.
scada_add_test(scada-driver-refused-root-test KIND integration
  SOURCES driver_refused_root_integration_test.cpp
  DEPENDS scada::tagd scada::tag scada::service scada::test-support
    scada::driver scada::conf scada::confstore
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_DRV_TEST_COMMAND=${drv_test_command}"
    "SCADA_DRIVER_TEST_SIM_COMMAND=${driver_sim_command}"
    "SCADA_TEST_AS_USER_COMMAND=${as_user_command}")
set_tests_properties(scada-driver-refused-root-test PROPERTIES LABELS root
  RESOURCE_LOCK scada-check-user)
add_dependencies(scada-driver-refused-root-test
  scada-tagd scada-drv-test scada-driver-test-sim scada-test-as-user)

# scada-conf's main thread leaves the policy it was started with, and says
# so once when it may not (#545, D-360): its modes run as the user 65533,
# so the label `root`.
scada_add_test(scada-conf-main-policy-root-test KIND integration
  SOURCES main_policy_root_integration_test.cpp
  DEPENDS scada::test-support
  ENVIRONMENT
    "SCADA_CONF_COMMAND=$<TARGET_FILE:scada-conf>"
    "SCADA_TEST_AS_USER_COMMAND=${as_user_command}")
set_tests_properties(scada-conf-main-policy-root-test PROPERTIES LABELS root
  RESOURCE_LOCK scada-check-user)
add_dependencies(scada-conf-main-policy-root-test scada-conf scada-test-as-user)
# The reload on the reference load (D-223) is a performance test: run by
# `ctest --preset perf`, with the release flags, and not by the
# integration runs.
set_tests_properties(
  scada-driver-process-integration-test.ReferenceReload
  PROPERTIES LABELS perf)
scada_perf_share(SHARE 2 TARGETS scada-driver-process-integration-test
  TESTS scada-driver-process-integration-test.ReferenceReload)
# The check mode of the real scada-drv-test (CS 13.1, conformance test 22;
# D-211), and of scada-io (D-358): stage 7's runner on each, and their
# system calls traced. Not in a
# sanitizer build: no program built with a sanitizer runs as a check child
# (D-203). It drops children to one user, as the check runner's tests do.
if(SCADA_SANITIZER STREQUAL "")
  add_executable(scada-driver-check-trace-probe check_trace_probe_main.cpp)
  scada_add_test(scada-driver-check-integration-test KIND integration
    SOURCES driver_check_integration_test.cpp check_trace.cpp
    DEPENDS scada::driver scada::conf scada::confchild scada::test-support
    SUITES CheckTrace
    ENVIRONMENT
      "SCADA_DRV_TEST_COMMAND=$<TARGET_FILE:scada-drv-test>"
      "SCADA_IO_COMMAND=$<TARGET_FILE:scada-io>"
      "SCADA_DRV_MODBUS_COMMAND=$<TARGET_FILE:scada-drv-modbus>"
      "SCADA_CONF_COMMAND=$<TARGET_FILE:scada-conf>"
      "SCADA_CHECK_TRACE_PROBE=$<TARGET_FILE:scada-driver-check-trace-probe>")
  add_dependencies(scada-driver-check-integration-test scada-drv-test
    scada-io scada-drv-modbus scada-conf scada-driver-check-trace-probe)
  # Test 22's trace (the suite CheckTrace) as root only: a check makes
  # itself non-dumpable (D-418), and only a tracer with CAP_SYS_PTRACE can
  # still see what its opens gave. The tracer alone is root: the program it
  # traces drops to the check user. The stage-7 runs (`.others`) stay
  # unprivileged.
  set_tests_properties(scada-driver-check-integration-test.CheckTrace
    PROPERTIES LABELS root)
  target_include_directories(scada-driver-check-integration-test PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
  set_tests_properties(scada-driver-check-integration-test.CheckTrace
    scada-driver-check-integration-test.others
    PROPERTIES RESOURCE_LOCK scada-check-user)
endif()
# Conformance test 29, its first part: the scan thread's system calls
# (#287, D-252). The tracer needs a native build without a sanitizer.
if(NOT SCADA_SANITIZER AND NOT CMAKE_CROSSCOMPILING)
  scada_add_test(scada-driver-scan-trace-integration-test KIND integration
    SOURCES scan_trace_integration_test.cpp
    DEPENDS scada::test-support
    ENVIRONMENT
      "SCADA_SCAN_TRACE_PROBE=$<TARGET_FILE:scada-driver-scan-trace-probe>")
  add_dependencies(scada-driver-scan-trace-integration-test
    scada-driver-scan-trace-probe)
endif()
# The TagWriter of a worker, tested in this process (its header is the
# library's own, not installed).
target_include_directories(scada-driver-process-integration-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/src
  # The expanded files of the store tests are written from YAML as the
  # driver's unit tests write them (compile_fixture.h).
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)

# A driver of local I/O (#107 slice 107-c1b1, D-305): scada-drv-scan-test,
# `Driver(const Hal&, ...)` on the test HAL with scripted faults, from a
# version store, against scada-tagd.
scada_test_command(drv_scan_test_command scada-drv-scan-test)
# scada-io itself on the simulator (107-c1b2), its state made by the tool.
scada_test_command(io_command scada-io)
scada_test_command(io_sim_command scada-io-sim)
# Its stop step, never found through PATH (D-354): the test's environment
# names the built executable.
scada_test_command(io_safe_command scada-io-safe)
scada_test_command(io_held_command scada-io-held)
# The process `control` that the fail-safe tests kill (conformance test 37);
# not a CTest test and not installed.
add_executable(scada-tag-control-stand-in control_stand_in_main.cpp)
target_link_libraries(scada-tag-control-stand-in PRIVATE scada::tag)
scada_target_defaults(scada-tag-control-stand-in)
scada_test_command(control_stand_in_command scada-tag-control-stand-in)
# The programs every test of scada-driver-scan-integration-test runs, its
# root and perf tests included.
set(scan_base_env
  "SCADA_TAGD_COMMAND=${tagd_command}"
  "SCADA_DRV_SCAN_TEST_COMMAND=${drv_scan_test_command}"
  "SCADA_IO_COMMAND=${io_command}"
  "SCADA_IO_SIM_COMMAND=${io_sim_command}"
  "SCADA_IO_SAFE_COMMAND=${io_safe_command}"
  "SCADA_IO_HELD_COMMAND=${io_held_command}"
  "SCADA_CONTROL_STAND_IN_COMMAND=${control_stand_in_command}")
set(scan_env ${scan_base_env})
# Conformance test 3's process row on scada-io (D-312): its counted build,
# which exists only outside the sanitizer builds.
if(NOT SCADA_SANITIZER)
  scada_test_command(io_counted_command scada-io-counted)
  list(APPEND scan_env "SCADA_IO_COUNTED_COMMAND=${io_counted_command}")
  # The kernel setting under which the counted bound of 0 minor faults
  # holds, required as for scada-tag-rt-integration-test above (D-357).
  if("$ENV{SCADA_REQUIRE_NO_UNEVICTABLE_COMPACTION}" STREQUAL "1")
    list(APPEND scan_env "SCADA_REQUIRE_NO_UNEVICTABLE_COMPACTION=1")
  endif()
endif()
# Conformance test 29's process row on scada-io (107-c1b3): the same
# executable, run by the tracer that follows its thread `io.scan`.
if(NOT SCADA_SANITIZER AND NOT CMAKE_CROSSCOMPILING)
  list(APPEND scan_env
    "SCADA_IO_TRACED_COMMAND=$<TARGET_FILE:scada-trace-threads>|io.scan|${io_command}")
endif()
# The suites that tests of their own run, as root or as a measurement (see
# below); the parts leave them out.
set(scan_own_tests IoIioDummy.* ScanRealtime.* ScanRealtimeOutputs.*)
if(SCADA_IO_GPIO AND SCADA_IO_HAVE_GPIO_V2)
  # IoGpioSimReplace and IoGpioSimCrash need the tracer, so only a native
  # build without a sanitizer has them.
  set(gpio_outputs_tests IoGpioSimOutputs.*)
  if(NOT SCADA_SANITIZER AND NOT CMAKE_CROSSCOMPILING)
    list(APPEND gpio_outputs_tests IoGpioSimReplace.* IoGpioSimCrash.*)
  endif()
  list(APPEND scan_own_tests IoGpioSim.* ${gpio_outputs_tests} IoGpioBoard.*)
endif()
if(NOT SCADA_SANITIZER)
  list(APPEND scan_own_tests IoMemoryPerf.*)
endif()
# Nine CTest tests of a few suites each and `.shares`, which checks that
# they and the tests below run each test case once (#676, D-413): the
# executable as one test took 293 to 296 s of its 300 in CI. D-270 sets
# each part's limit by its rule: 2.4 times its longest CI time, rounded up
# to 30 s, at least 120 s, from its times in the run of #697 (D-413). No
# limit is set above the rule's value without a reason recorded there. A
# new suite lands in `.others`; the suites compiled only in some builds
# (Counted, Traced, Timed) are there too, so that no part is empty.
# `.scan-counters` and `.io-counters` hold the tests that wait for the
# system tags' 10 s counters (D-389). `.io-control` and `.io-held` came out
# of `.io-process`, `.io-outputs` and `.others` when main's new tests took
# those three past the rule (#697, D-413): a part that comes near its rule
# again is split again, by suite.
scada_add_test(scada-driver-scan-integration-test KIND integration
  SOURCES driver_scan_integration_test.cpp
  DEPENDS scada::tagd scada::tag scada::service scada::test-support
    scada::driver scada::conf scada::confstore scada::io
  ENVIRONMENT ${scan_env}
  SHARES
    scan "ScanProcess" 150
    scan-counters "ScanCounters" 120
    scan-commands "ScanCommandsProcess:ScanOutputChange" 120
    io-process "IoProcess:IoDisabledProcess" 120
    io-control "IoControlLost" 180
    io-counters "IoCounters" 150
    io-outputs "IoOutputCommands:IoOutputChange:IoCommands" 150
    io-held "IoOutputs:IoStopStep:IoOutputHeldChange" 150
  EXCLUDE ${scan_own_tests}
  TIMEOUT 210)
add_dependencies(scada-driver-scan-integration-test
  scada-tagd scada-drv-scan-test scada-io scada-io-sim
  scada-io-safe scada-io-held scada-tag-control-stand-in)
# D-410's slow-call rule under a real SCHED_FIFO, without the tests'
# assumption (#710, D-421): the suites ScanRealtime and ScanRealtimeOutputs,
# a test of their own. They need SCHED_FIFO, which root is granted, so the
# label is `root`; where it is not granted the program ends with status 77
# before any test runs (D-294). D-270's least limit, 120 s.
add_test(NAME scada-driver-scan-realtime-root-test
  COMMAND scada-driver-scan-integration-test
    "--gtest_filter=ScanRealtime.*:ScanRealtimeOutputs.*")
set_tests_properties(scada-driver-scan-realtime-root-test PROPERTIES
  LABELS root
  TIMEOUT 120
  ENVIRONMENT "${SCADA_TEST_ENVIRONMENT};${scan_env}"
  SKIP_RETURN_CODE 77)
# scada-io against the kernel's GPIO simulator (#107 slice 107-g, D-345):
# the suite IoGpioSim, a test of its own. It makes its chips through
# configfs, so it needs root and the gpio-sim module with configfs
# mounted; it loads and mounts nothing itself. Labels `root` and `board`:
# where any of these is missing its program ends with status 77 before any
# test runs (D-294), and CTest reports it as not run. Only where the gpio
# backend is built.
if(SCADA_IO_GPIO AND SCADA_IO_HAVE_GPIO_V2)
  target_sources(scada-driver-scan-integration-test PRIVATE gpio_sim.cpp
    line_order.cpp)
  # The board test's chip lookup and bus walk (107-f3, D-407).
  target_link_libraries(scada-driver-scan-integration-test PRIVATE scada::io)
  target_compile_definitions(scada-driver-scan-integration-test PRIVATE
    SCADA_IT_GPIO_SIM=1)
  set(gpio_sim_env "${SCADA_TEST_ENVIRONMENT};${scan_base_env}")
  # Where the environment of the configure step has
  # SCADA_REQUIRE_GPIO_SIM=1 (the pipeline's hosted runners, which load the
  # module, D-348), a missing gpio-sim fails the test instead of skipping
  # it. It goes into the test's own environment because `sudo ctest` drops
  # the caller's.
  if("$ENV{SCADA_REQUIRE_GPIO_SIM}" STREQUAL "1")
    list(APPEND gpio_sim_env "SCADA_REQUIRE_GPIO_SIM=1")
  endif()
  add_test(NAME scada-io-gpio-sim-root-test
    COMMAND scada-driver-scan-integration-test "--gtest_filter=IoGpioSim.*")
  # D-270's rule as amended (2.4 times the longest CI time, rounded up to
  # 30 s, at least 120 s): 8.07 s on ARM64 and 8.05 s on x86-64 in the
  # first run (D-348) give 120 s.
  # RESOURCE_LOCK: one gpio-sim test at a time on a machine, without
  # holding every other test back as RUN_SERIAL would.
  set_tests_properties(scada-io-gpio-sim-root-test PROPERTIES
    LABELS "root;board"
    TIMEOUT 120
    RESOURCE_LOCK gpio-sim
    ENVIRONMENT "${gpio_sim_env}"
    SKIP_RETURN_CODE 77)
  # scada-io and its stop step driving outputs on gpio-sim (#107 slice
  # 107-g3d-2, D-411): the suites IoGpioSimOutputs and IoGpioSimCrash. Needs,
  # labels and lock as above. scada-trace-lines runs the product's programs
  # under a tracer that reads each line's level as they give it up; native
  # builds without a sanitizer only, as every tracer's.
  set(gpio_outputs_env "${gpio_sim_env}")
  if(NOT SCADA_SANITIZER AND NOT CMAKE_CROSSCOMPILING)
    add_executable(scada-trace-lines gpio_line_trace_main.cpp)
    target_link_libraries(scada-trace-lines PRIVATE scada::test-support)
    scada_target_defaults(scada-trace-lines)
    add_dependencies(scada-driver-scan-integration-test scada-trace-lines)
    list(APPEND gpio_outputs_env
      "SCADA_IO_LINES_COMMAND=$<TARGET_FILE:scada-trace-lines>|${io_command}"
      "SCADA_IO_SAFE_LINES_COMMAND=$<TARGET_FILE:scada-trace-lines>|${io_safe_command}"
      "SCADA_IO_TRACED_COMMAND=$<TARGET_FILE:scada-trace-threads>|io.scan|${io_command}")
  endif()
  # The checker of the tracer's records, on records written by hand: every
  # build, the sanitizers' too.
  scada_add_test(scada-line-order-unit-test KIND unit
    SOURCES line_order_test.cpp line_order.cpp)
  if(NOT SCADA_SANITIZER AND NOT CMAKE_CROSSCOMPILING)
    scada_add_test(scada-trace-lines-test KIND integration
      SOURCES trace_lines_test.cpp
      DEPENDS scada::test-support
      ENVIRONMENT
        "SCADA_TRACE_LINES_DIR=/nonexistent"
        "SCADA_TRACE_LINES=$<TARGET_FILE:scada-trace-lines>"
        "SCADA_THREAD_TRACE_PROBE=$<TARGET_FILE:scada-thread-trace-probe>")
    add_dependencies(scada-trace-lines-test scada-trace-lines
      scada-thread-trace-probe)
    # The negative control of the order assertions (the committee's review of
    # PR 692): a program that takes and gives up a line in a wrong order, under
    # the product tests' tracer and checker. Test targets, never installed.
    # Needs, labels, lock and limit as the other gpio-sim tests.
    add_executable(scada-gpio-line-order gpio_line_order_main.cpp)
    target_link_libraries(scada-gpio-line-order PRIVATE scada::test-support)
    scada_target_defaults(scada-gpio-line-order)
    set(line_order_env
      "SCADA_TRACE_LINES=$<TARGET_FILE:scada-trace-lines>"
      "SCADA_GPIO_LINE_ORDER=$<TARGET_FILE:scada-gpio-line-order>")
    if("$ENV{SCADA_REQUIRE_GPIO_SIM}" STREQUAL "1")
      list(APPEND line_order_env "SCADA_REQUIRE_GPIO_SIM=1")
    endif()
    scada_add_test(scada-io-gpio-sim-order-root-test KIND integration
      SOURCES gpio_sim_order_test.cpp gpio_sim.cpp line_order.cpp
      DEPENDS scada::test-support
      ENVIRONMENT ${line_order_env}
      TIMEOUT 120)
    set_tests_properties(scada-io-gpio-sim-order-root-test PROPERTIES
      LABELS "root;board"
      RESOURCE_LOCK gpio-sim
      SKIP_RETURN_CODE 77)
    add_dependencies(scada-io-gpio-sim-order-root-test scada-trace-lines
      scada-gpio-line-order)
  endif()
  list(JOIN gpio_outputs_tests ":" gpio_outputs_filter)
  add_test(NAME scada-io-gpio-sim-outputs-root-test
    COMMAND scada-driver-scan-integration-test
      "--gtest_filter=${gpio_outputs_filter}")
  # Its first run in the pipeline took 23.9 s: D-270's floor of 120 s.
  set_tests_properties(scada-io-gpio-sim-outputs-root-test PROPERTIES
    LABELS "root;board"
    TIMEOUT 120
    RESOURCE_LOCK gpio-sim
    ENVIRONMENT "${gpio_outputs_env}"
    SKIP_RETURN_CODE 77)
  # scada-io on a board's GPIO chip off the platform bus (#107 slice 107-f3,
  # D-407): the suite IoGpioBoard, a test of its own, labelled `root` and
  # `board`. A board runner names its expander chip and one input line in
  # the configure step's environment (SCADA_IO_OFF_PLATFORM_CHIP, its
  # label; SCADA_IO_OFF_PLATFORM_LINE, an offset or a name). Without such a
  # chip it ends with status 77 and CTest reports it as not run, with the
  # reason; with SCADA_REQUIRE_OFF_PLATFORM_GPIO=1 it fails instead. They go
  # into the test's own environment because `sudo ctest` drops the caller's.
  set(board_env "${SCADA_TEST_ENVIRONMENT};${scan_base_env}")
  foreach(board_var SCADA_IO_OFF_PLATFORM_CHIP SCADA_IO_OFF_PLATFORM_LINE
          SCADA_REQUIRE_OFF_PLATFORM_GPIO)
    if(DEFINED ENV{${board_var}})
      list(APPEND board_env "${board_var}=$ENV{${board_var}}")
    endif()
  endforeach()
  add_test(NAME scada-io-gpio-board-root-test
    COMMAND scada-driver-scan-integration-test "--gtest_filter=IoGpioBoard.*")
  # No CI time yet: D-270's floor of 120 s, as gpio-sim's.
  set_tests_properties(scada-io-gpio-board-root-test PROPERTIES
    LABELS "root;board"
    TIMEOUT 120
    ENVIRONMENT "${board_env}"
    SKIP_RETURN_CODE 77)
  # The backend's outputs on the same simulator, through the HAL and with no
  # process (107-g3, D-411): what the unit tests' made-up kernel assumes of
  # the real one. Needs, labels, lock and limit as above.
  scada_add_test(scada-io-gpio-sim-hal-root-test KIND integration
    SOURCES gpio_sim_hal_test.cpp gpio_sim.cpp
    DEPENDS scada::io scada::driver scada::conf scada::test-support
    TIMEOUT 120)
  target_include_directories(scada-io-gpio-sim-hal-root-test PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-io/tests
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
  set_tests_properties(scada-io-gpio-sim-hal-root-test PROPERTIES
    LABELS "root;board"
    RESOURCE_LOCK gpio-sim
    SKIP_RETURN_CODE 77)
  if("$ENV{SCADA_REQUIRE_GPIO_SIM}" STREQUAL "1")
    set_property(TEST scada-io-gpio-sim-hal-root-test APPEND PROPERTY
      ENVIRONMENT "SCADA_REQUIRE_GPIO_SIM=1")
  endif()
else()
  target_compile_definitions(scada-driver-scan-integration-test PRIVATE
    SCADA_IT_GPIO_SIM=0)
endif()
# scada-io against the kernel's IIO dummy driver (#107 slice 107-h2, D-403):
# the suite IoIioDummy, a test of its own. It makes its devices through
# configfs, so it needs root and the iio_dummy module with configfs mounted;
# it loads and mounts nothing itself. Labels `root` and `board`: where any
# of these is missing its program ends with status 77 before any test runs
# (D-294), and CTest reports it as not run. The `iio` backend is in every
# build.
target_sources(scada-driver-scan-integration-test PRIVATE iio_dummy.cpp)
set(iio_env "${SCADA_TEST_ENVIRONMENT};${scan_base_env}")
# Where the environment of the configure step has
# SCADA_REQUIRE_IIO_DUMMY=1 (the pipeline's hosted runners, which load the
# module, D-403), a missing iio_dummy fails the test instead of skipping it.
# It goes into the test's own environment because `sudo ctest` drops the
# caller's.
if("$ENV{SCADA_REQUIRE_IIO_DUMMY}" STREQUAL "1")
  list(APPEND iio_env "SCADA_REQUIRE_IIO_DUMMY=1")
endif()
add_test(NAME scada-io-iio-dummy-root-test
  COMMAND scada-driver-scan-integration-test "--gtest_filter=IoIioDummy.*")
# D-270's rule (2.4 times the longest CI time, rounded up to 30 s, at least
# 120 s): 5.55 s on ARM64 and on x86-64 in the first run (D-403) give
# 120 s. RESOURCE_LOCK: one iio_dummy test at a time on a machine.
set_tests_properties(scada-io-iio-dummy-root-test PROPERTIES
  LABELS "root;board"
  TIMEOUT 120
  RESOURCE_LOCK iio-dummy
  ENVIRONMENT "${iio_env}"
  SKIP_RETURN_CODE 77)
# The memory of scada-io at a generation change (D-355), measured only.
if(NOT SCADA_SANITIZER)
  # Compiled only here, where this test runs it (D-413).
  target_compile_definitions(scada-driver-scan-integration-test PRIVATE
    SCADA_IT_MEMORY_PERF=1
    SCADA_IO_LIMIT_MEMLOCK_BYTES=${SCADA_IO_LIMIT_MEMLOCK_BYTES})
  set(memory_env "${SCADA_TEST_ENVIRONMENT};${scan_base_env}")
  # As root, so that the memory lock is not refused, and with the one arena
  # that the unit of scada-io sets (D-312): the figure is its LimitMEMLOCK's.
  list(APPEND memory_env "MALLOC_ARENA_MAX=1")
  add_test(NAME scada-io-memory-perf-test
    COMMAND scada-driver-scan-integration-test "--gtest_filter=IoMemoryPerf.*")
  set_tests_properties(scada-io-memory-perf-test PROPERTIES
    LABELS "perf;perf-root" TIMEOUT 120 RUN_SERIAL ON
    ENVIRONMENT "${memory_env}")
  scada_perf_share(SHARE 2 TARGETS scada-driver-scan-integration-test
    TESTS scada-io-memory-perf-test
    ROOT_TESTS scada-io-memory-perf-test)
endif()
# The expanded files are written from YAML as the driver's unit tests
# write them (compile_fixture.h).
target_include_directories(scada-driver-scan-integration-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
# scada-io in its installed unit under systemd (#107 107-e2c, D-417): the
# staged tree's unit and drop-ins under a name of the run's own in
# /run/systemd/system/, run as nobody. Label `root` and the lock the nobody
# root tests share; it stages the install tree itself, in a directory of
# its own, so that root leaves nothing in the install tests' tree. Where
# systemd is not the service manager its program ends with 77 before any
# test (D-348's rule); where the configure step's environment has
# SCADA_REQUIRE_SYSTEMD=1 (the pipeline's hosted runners) it fails there
# instead, read into the test's own environment since `sudo ctest` drops
# the caller's. The drop-in's own text is checked without root or systemd
# by a test of its own.
scada_add_test(scada-io-unit-root-test KIND integration
  SOURCES io_unit_root_integration_test.cpp
  DEPENDS scada::tagd scada::tag scada::service scada::test-support
    scada::driver scada::conf scada::confstore scada::io
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAGD_AS_USER_COMMAND=${as_user_command}|65534|65534|${tagd_command}"
    "SCADA_IO_COMMAND=${io_command}"
    "SCADA_IO_SAFE_COMMAND=${io_safe_command}"
    "SCADA_IO_SIM_COMMAND=${io_sim_command}"
    "SCADA_CMAKE_COMMAND=${CMAKE_COMMAND}"
    "SCADA_BUILD_DIR=${CMAKE_BINARY_DIR}"
  # `.systemd` is the root test; `.others` holds the drop-in's text test,
  # which needs neither root nor systemd. `.systemd`'s limit by D-270's rule,
  # max(120, 2.4 x the longest CI time), rounded up to 30 s: 9.04 s
  # (ARM64) and 8.97 s (x86-64) in PR 695's CI give 21.7 s, so 120 s.
  SHARES
    systemd "IoUnit" 120
  TIMEOUT 60)
target_include_directories(scada-io-unit-root-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
set_tests_properties(scada-io-unit-root-test.systemd PROPERTIES
  LABELS root
  RESOURCE_LOCK scada-check-user
  SKIP_RETURN_CODE 77)
if("$ENV{SCADA_REQUIRE_SYSTEMD}" STREQUAL "1")
  set_property(TEST scada-io-unit-root-test.systemd APPEND PROPERTY
    ENVIRONMENT "SCADA_REQUIRE_SYSTEMD=1")
endif()
add_dependencies(scada-io-unit-root-test
  scada-tagd scada-io scada-io-sim scada-io-safe scada-test-as-user)

# scada-io starts no child that could hold its lines after its death
# (D-354). A sanitizer's runtime refers to such functions itself.
if(NOT SCADA_SANITIZER)
  add_test(NAME scada-io-no-child
    COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}"
      "-DPROGRAM=$<TARGET_FILE:scada-io>"
      "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/no_child_check.cmake")
  set_tests_properties(scada-io-no-child PROPERTIES
    LABELS integration TIMEOUT 60)
endif()
# The tests' assumption of realtime (D-410) is scada-drv-scan-test's alone:
# no production program carries the option's name.
foreach(program IN ITEMS scada-io scada-io-safe scada-drv-modbus
    scada-drv-scan-test)
  set(present OFF)
  if(program STREQUAL "scada-drv-scan-test")
    set(present ON)
  endif()
  add_test(NAME ${program}-test-only-option
    COMMAND "${CMAKE_COMMAND}" "-DPROGRAM=$<TARGET_FILE:${program}>"
      "-DEXPECT_PRESENT=${present}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/test_only_option_check.cmake")
  set_tests_properties(${program}-test-only-option PROPERTIES
    LABELS integration TIMEOUT 60)
endforeach()
# The counted build and the tracer, whose commands are in scan_env above.
if(NOT SCADA_SANITIZER)
  # SCADA_IO_TIMED: the wake's timing test (D-331), whose timing means
  # nothing under a sanitizer's runtime.
  target_compile_definitions(scada-driver-scan-integration-test PRIVATE
    SCADA_IO_COUNTED=1 SCADA_IO_TIMED=1)
  add_dependencies(scada-driver-scan-integration-test scada-io-counted)
endif()
if(NOT SCADA_SANITIZER AND NOT CMAKE_CROSSCOMPILING)
  target_compile_definitions(scada-driver-scan-integration-test PRIVATE
    SCADA_IO_TRACED=1)
  add_dependencies(scada-driver-scan-integration-test scada-trace-threads)
endif()

# The orders of local I/O from a request to the line (107-c2a, D-335): the
# driver's own threads in the test, over the test HAL and scada-tagd, with
# the outputs that scada-io refuses until 107-c2b.
scada_add_test(scada-scan-commands-integration-test KIND integration
  SOURCES scan_commands_integration_test.cpp
  DEPENDS scada::tagd scada::tag scada::service scada::test-support
    scada::driver scada::conf scada-drv-scan-test-support
  ENVIRONMENT "SCADA_TAGD_COMMAND=${tagd_command}")
add_dependencies(scada-scan-commands-integration-test scada-tagd)
target_include_directories(scada-scan-commands-integration-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/src
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
target_compile_definitions(scada-scan-commands-integration-test PRIVATE
  "SCADA_DRIVER_WORKER_STACK_BYTES=$<TARGET_PROPERTY:libscada-driver,SCADA_DRIVER_WORKER_STACK_BYTES>")

# The Modbus driver process (issue #105, D-257): scada-drv-modbus --store
# against scada-tagd and scada-modbus-sim.
scada_test_command(drv_modbus_command scada-drv-modbus)
scada_test_command(modbus_sim_command scada-modbus-sim)
scada_add_test(scada-drv-modbus-process-integration-test KIND integration
  SOURCES drv_modbus_integration_test.cpp
    drv_modbus_conformance_integration_test.cpp
    drv_modbus_write_integration_test.cpp
  DEPENDS scada::tagd scada::tag scada::service scada::test-support
    scada::driver scada::drv-modbus scada::conf scada::confstore
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_DRV_MODBUS_COMMAND=${drv_modbus_command}"
    "SCADA_MODBUS_SIM_COMMAND=${modbus_sim_command}"
  # One CTest test per suite: the conformance tests against the simulator
  # (libs/scada-drv-modbus/conformance.md) run apart from the process tests.
  SUITES ModbusProcess ModbusConformance ModbusScheduling ModbusMerging ModbusWrites
    ModbusCommands OfFiveAndTwenty/ModbusGateway ModbusRtuOverTcp
    ModbusRtuOverTcpWrites ModbusRtuOverTcpCommands ModbusRtu ModbusRtuWrites
    ModbusRtuCommands ModbusRtuPortVanish Rates/ModbusRtuLine
    ModbusRtuLateAnswer OfFiveAndTwenty/ModbusRtuOverTcpGateway
    OfFiveAndTwenty/ModbusRtuGateway ModbusRtuOverTcpProcess ModbusRtuProcess)
add_dependencies(scada-drv-modbus-process-integration-test
  scada-tagd scada-drv-modbus scada-modbus-sim)
# The 300-device test of phase 2 (#108, slice 108-a; D-338): the tree of
# configuration schemas 14, committed through the operator's path with the
# real validation children, run by scada-drv-modbus and scada-tagd against
# one scada-modbus-sim serving every channel. A root test: the committed tag
# set names scada-tagd's and the driver's users, two distinct uids, so the
# test starts each as its user (D-338). It shares the check user's lock and
# runs alone: its rate gate measures the driver, not the tests beside it.
# In a sanitizer build the commit's children cannot run (D-337, #523): the
# fixture makes the version in-process instead (SCADA_300_SANITIZER_BUILD; D-338).
# TIMEOUT by D-270's rule: at least 2.4 times the longest time measured,
# rounded up to 30 s; tsan 100.7 s locally (D-338), so 270 s, to be checked
# against the CI runners' times.
# Three CTest tests: `.others`, the rate test (108-a, D-338),
# `.Modbus300Demotion`, two units dying and coming back during the run
# (108-b, D-339), with a TIMEOUT of its own below, and `.Modbus300Perf`,
# the performance form (108-e, D-340), below the others.
scada_add_test(scada-drv-modbus-300-integration-test KIND integration
  TIMEOUT 270
  SOURCES drv_modbus_300_integration_test.cpp
    drv_modbus_300_demotion_integration_test.cpp
  DEPENDS scada::tagd scada::tag scada::service scada::test-support
    scada::driver scada::drv-modbus scada::conf scada::confstore
    scada::confctl
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_TAGD_AS_USER_COMMAND=${as_user_command}|65534|65534|${tagd_command}"
    "SCADA_TEST_AS_USER_COMMAND=${as_user_command}"
    "SCADA_DRV_MODBUS_COMMAND=${drv_modbus_command}"
    "SCADA_MODBUS_SIM_COMMAND=${modbus_sim_command}"
    "SCADA_CONF_EXECUTABLE=$<TARGET_FILE:scada-conf>"
    "SCADA_DRV_MODBUS_EXECUTABLE=$<TARGET_FILE:scada-drv-modbus>"
  SUITES Modbus300Demotion Modbus300Perf)
add_dependencies(scada-drv-modbus-300-integration-test
  scada-tagd scada-drv-modbus scada-modbus-sim scada-conf scada-test-as-user)
target_include_directories(scada-drv-modbus-300-integration-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests
  ${PROJECT_SOURCE_DIR}/libs/scada-confctl/tests
  ${PROJECT_SOURCE_DIR}/libs/scada-conf/tests
  ${PROJECT_SOURCE_DIR}/libs/scada-conf/src)
target_compile_definitions(scada-drv-modbus-300-integration-test PRIVATE
  "SCADA_300_SANITIZER_BUILD=$<IF:$<STREQUAL:${SCADA_SANITIZER},>,0,1>")
set_tests_properties(scada-drv-modbus-300-integration-test.others
  scada-drv-modbus-300-integration-test.Modbus300Demotion PROPERTIES
  LABELS root RESOURCE_LOCK scada-check-user RUN_SERIAL TRUE)
# The demotion test's own TIMEOUT by D-270's rule: 2.4 times the longest
# tsan run measured (39.5 s), rounded up to 30 s, at least 120 s (D-339).
set_tests_properties(scada-drv-modbus-300-integration-test.Modbus300Demotion
  PROPERTIES TIMEOUT 120)
# The performance form (108-e, D-340): run by `ctest --preset perf`, with
# the release flags, as root, and by no functional run. The label
# `perf-root` lets the perf jobs run it with sudo and the rest without (a
# pipeline change, on D-338's precedent). Its window is
# SCADA_300_PERF_WINDOW_SECONDS long: 60 s in the pipeline, 600 s in the
# measurements job, which configures its own build. Its TIMEOUT by D-270's
# rule: 2.4 times the window plus SCADA_300_PERF_OVERHEAD_SECONDS, the
# longest time measured around the window (start, steady state, settling
# and stop), rounded up to 30 s, at least 120 s.
set(SCADA_300_PERF_WINDOW_SECONDS 60 CACHE STRING
  "Window of the 300-device perf test, in s (60 to 700; D-340)")
if(NOT SCADA_300_PERF_WINDOW_SECONDS MATCHES "^[0-9]+$"
   OR SCADA_300_PERF_WINDOW_SECONDS LESS 60
   OR SCADA_300_PERF_WINDOW_SECONDS GREATER 700)
  message(FATAL_ERROR "SCADA_300_PERF_WINDOW_SECONDS: 60 to 700")
endif()
set(SCADA_300_PERF_OVERHEAD_SECONDS 40)
math(EXPR scada_300_perf_timeout
  "((((${SCADA_300_PERF_WINDOW_SECONDS} + ${SCADA_300_PERF_OVERHEAD_SECONDS}) * 24 / 10) + 29) / 30) * 30")
if(scada_300_perf_timeout LESS 120)
  set(scada_300_perf_timeout 120)
endif()
set_tests_properties(scada-drv-modbus-300-integration-test.Modbus300Perf
  PROPERTIES LABELS "perf;perf-root" RESOURCE_LOCK scada-check-user
  RUN_SERIAL TRUE TIMEOUT ${scada_300_perf_timeout})
set_property(TEST scada-drv-modbus-300-integration-test.Modbus300Perf APPEND
  PROPERTY ENVIRONMENT
  "SCADA_300_WINDOW_SECONDS=${SCADA_300_PERF_WINDOW_SECONDS}")
scada_perf_share(SHARE 3 TARGETS scada-drv-modbus-300-integration-test
  scada-tagd scada-drv-modbus scada-modbus-sim scada-conf scada-test-as-user
  TESTS scada-drv-modbus-300-integration-test.Modbus300Perf
  ROOT_TESTS scada-drv-modbus-300-integration-test.Modbus300Perf)
# The in-process version of the sanitizer builds is the operator's (PR
# 538's review; D-338): the same tree committed both ways gives the same
# version directory but for stage 7's checked builds and the validator.
# Not in the sanitizer builds, where the operator's path cannot run (D-337,
# #523). Root, as the test above.
if(NOT SCADA_SANITIZER)
  scada_add_test(scada-drv-modbus-300-version-root-test KIND integration
    SOURCES drv_modbus_300_version_root_integration_test.cpp
    DEPENDS scada::tagd scada::tag scada::service scada::test-support
      scada::driver scada::drv-modbus scada::conf scada::confstore
      scada::confctl
    ENVIRONMENT
      "SCADA_TAGD_COMMAND=${tagd_command}"
      "SCADA_TAGD_AS_USER_COMMAND=${as_user_command}|65534|65534|${tagd_command}"
      "SCADA_TEST_AS_USER_COMMAND=${as_user_command}"
      "SCADA_DRV_MODBUS_COMMAND=${drv_modbus_command}"
      "SCADA_MODBUS_SIM_COMMAND=${modbus_sim_command}"
      "SCADA_CONF_EXECUTABLE=$<TARGET_FILE:scada-conf>"
      "SCADA_DRV_MODBUS_EXECUTABLE=$<TARGET_FILE:scada-drv-modbus>")
  add_dependencies(scada-drv-modbus-300-version-root-test
    scada-tagd scada-drv-modbus scada-modbus-sim scada-conf scada-test-as-user)
  target_include_directories(scada-drv-modbus-300-version-root-test PRIVATE
    ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests
    ${PROJECT_SOURCE_DIR}/libs/scada-confctl/tests
    ${PROJECT_SOURCE_DIR}/libs/scada-conf/tests
    ${PROJECT_SOURCE_DIR}/libs/scada-conf/src)
  target_compile_definitions(scada-drv-modbus-300-version-root-test PRIVATE
    "SCADA_300_SANITIZER_BUILD=0")
  set_tests_properties(scada-drv-modbus-300-version-root-test PROPERTIES
    LABELS root RESOURCE_LOCK scada-check-user)
endif()

# A port that vanishes during a write (#106, r-3c): the simulator hangs up
# its pty, which needs root (`sudo ctest --preset root`).
set_tests_properties(
  scada-drv-modbus-process-integration-test.ModbusRtuPortVanish
  PROPERTIES LABELS root)
# The Modbus driver on a pty given to its user (#106, slice r-3c): it runs
# the driver and an open as another user, so it must run as root, with the
# label `root`, never beside the other tests of the users 65533 and 65534.
scada_add_test(scada-drv-modbus-serial-root-test KIND integration
  SOURCES drv_modbus_serial_root_integration_test.cpp
  DEPENDS scada::tagd scada::tag scada::service scada::test-support
    scada::driver scada::drv-modbus scada::conf scada::confstore
  ENVIRONMENT
    "SCADA_TAGD_COMMAND=${tagd_command}"
    "SCADA_DRV_MODBUS_COMMAND=${drv_modbus_command}"
    "SCADA_MODBUS_SIM_COMMAND=${modbus_sim_command}"
    "SCADA_TEST_AS_USER_COMMAND=${as_user_command}")
set_tests_properties(scada-drv-modbus-serial-root-test PROPERTIES
  LABELS root RESOURCE_LOCK scada-check-user)
add_dependencies(scada-drv-modbus-serial-root-test
  scada-tagd scada-drv-modbus scada-modbus-sim scada-test-as-user)
target_include_directories(scada-drv-modbus-serial-root-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
target_include_directories(scada-drv-modbus-process-integration-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
# The ModbusProcess suite again with a TMPDIR of 80 bytes (#435): the
# simulator's control socket is named relative to the test's temporary
# directory, so its path does not grow with TMPDIR, and a Unix socket's
# path holds at most 107 bytes. The directory is made here, at configure;
# the test has the suite's label, time limit and environment.
set(long_tmpdir "${CMAKE_CURRENT_BINARY_DIR}/long-tmpdir")
string(LENGTH "${long_tmpdir}" long_tmpdir_length)
if(long_tmpdir_length LESS 79)
  math(EXPR long_tmpdir_pad "79 - ${long_tmpdir_length}")
  string(REPEAT "x" ${long_tmpdir_pad} long_tmpdir_padding)
  string(APPEND long_tmpdir "/${long_tmpdir_padding}")
endif()
file(MAKE_DIRECTORY "${long_tmpdir}")
set(modbus_process_suite scada-drv-modbus-process-integration-test.ModbusProcess)
get_test_property(${modbus_process_suite} LABELS long_tmpdir_labels)
get_test_property(${modbus_process_suite} TIMEOUT long_tmpdir_timeout)
get_test_property(${modbus_process_suite} ENVIRONMENT long_tmpdir_environment)
add_test(NAME scada-drv-modbus-process-integration-test.LongTmpdir
  COMMAND scada-drv-modbus-process-integration-test
    --gtest_filter=ModbusProcess.*)
set_tests_properties(scada-drv-modbus-process-integration-test.LongTmpdir
  PROPERTIES
    LABELS "${long_tmpdir_labels}"
    TIMEOUT ${long_tmpdir_timeout}
    # A suite renamed away would match no test and pass.
    FAIL_REGULAR_EXPRESSION "${SCADA_NO_TEST_RUN}"
    ENVIRONMENT "${long_tmpdir_environment};TMPDIR=${long_tmpdir}")
