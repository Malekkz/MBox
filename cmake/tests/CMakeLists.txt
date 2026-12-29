# Tests of ScadaDependencies.cmake. Each configures the fixture project with
# one dependency list from cases/ and checks that the configuration fails
# with the right message, or succeeds and writes the right files.
#
# The allow-list is the real one, so these tests also prove what it rejects,
# unless a case names its own with ALLOWLIST.

set(scada_real_allowlist
  "${PROJECT_SOURCE_DIR}/third-party/licence-allowlist.json")

# scada_add_dependency_case(<name> LIST <case> [LINKS <names...>]
#   [USES_VERSION_OF <dependency>] [EXPECT_ERROR <regex>]
#   [CHECK_SCRIPT <file>] [ALLOWLIST <case>] [SYSTEM_INTERFACES <case>])
#
# In LINKS, write a generator expression as "@<...>": add_test would evaluate
# "$<...>" itself. run_case.cmake turns it back.
function(scada_add_dependency_case name)
  cmake_parse_arguments(PARSE_ARGV 1 arg ""
    "LIST;EXPECT_ERROR;CHECK_SCRIPT;USES_VERSION_OF;ALLOWLIST;SYSTEM_INTERFACES"
    "LINKS")
  list(JOIN arg_LINKS "|" links)
  set(allowlist "${scada_real_allowlist}")
  if(DEFINED arg_ALLOWLIST)
    set(allowlist
      "${CMAKE_CURRENT_SOURCE_DIR}/cases/${arg_ALLOWLIST}/licence-allowlist.json")
  endif()
  set(arguments
    "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/fixture"
    "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/${name}"
    "-DGENERATOR=${CMAKE_GENERATOR}"
    "-DMODULE_DIR=${PROJECT_SOURCE_DIR}/cmake"
    "-DLIST=${CMAKE_CURRENT_SOURCE_DIR}/cases/${arg_LIST}/dependencies.json"
    "-DALLOWLIST=${allowlist}"
    "-DLINKS=${links}"
    "-DUSES_VERSION_OF=${arg_USES_VERSION_OF}")
  if(DEFINED arg_SYSTEM_INTERFACES)
    list(APPEND arguments
      "-DSYSTEM_INTERFACES=${CMAKE_CURRENT_SOURCE_DIR}/cases/${arg_SYSTEM_INTERFACES}/system-interfaces.json")
  endif()
  if(DEFINED arg_EXPECT_ERROR)
    list(APPEND arguments "-DEXPECT_ERROR=${arg_EXPECT_ERROR}")
  endif()
  if(DEFINED arg_CHECK_SCRIPT)
    list(APPEND arguments
      "-DCHECK_SCRIPT=${CMAKE_CURRENT_SOURCE_DIR}/${arg_CHECK_SCRIPT}")
  endif()
  add_test(NAME dependency-check-${name}
    COMMAND "${CMAKE_COMMAND}" ${arguments}
      -P "${CMAKE_CURRENT_SOURCE_DIR}/run_case.cmake")
  set_tests_properties(dependency-check-${name} PROPERTIES
    LABELS unit TIMEOUT 60)
endfunction()

# Accepted.
scada_add_dependency_case(empty-list LIST empty CHECK_SCRIPT check_empty.cmake)
scada_add_dependency_case(listed LIST listed
  LINKS external::alpha alpha-raw Threads::Threads m
  CHECK_SCRIPT check_listed.cmake)
scada_add_dependency_case(listed-link-only LIST listed
  LINKS "@<LINK_ONLY:external::alpha>")

# Rejected: something is linked that is not in the list.
scada_add_dependency_case(unlisted-target LIST listed
  LINKS external::alpha external::beta
  EXPECT_ERROR "target 'own' links 'external::beta', which is not in the dependency list")
scada_add_dependency_case(unlisted-target-empty-list LIST empty
  LINKS external::alpha
  EXPECT_ERROR "target 'own' links 'external::alpha', which is not in the dependency list")
scada_add_dependency_case(unlisted-library-name LIST listed LINKS z
  EXPECT_ERROR "target 'own' links 'z', which is not in the dependency list")
scada_add_dependency_case(unlisted-link-only LIST listed
  LINKS "@<LINK_ONLY:external::beta>"
  EXPECT_ERROR "target 'own' links 'external::beta', which is not in the dependency list")
scada_add_dependency_case(unlisted-library-path LIST listed
  LINKS /somewhere/libbeta.a
  EXPECT_ERROR "target 'own' links '/somewhere/libbeta.a', which is not in the dependency list")
scada_add_dependency_case(uncheckable-expression LIST listed
  LINKS "@<TARGET_NAME_IF_EXISTS:external::beta>"
  EXPECT_ERROR "which cannot be checked")
scada_add_dependency_case(unlisted-vendored-directory LIST vendored
  EXPECT_ERROR "directory 'beta' next to the list is not a listed dependency")

# Rejected: the licence is not on the allow-list.
scada_add_dependency_case(gpl-licence LIST gpl
  EXPECT_ERROR "dependency 'alpha': licence 'GPL-3.0-only' is not on the allow-list")
scada_add_dependency_case(licence-expression LIST licence-expression
  EXPECT_ERROR "licence 'MIT OR GPL-3.0-only' is not on the allow-list")

# A licence allowed for some scopes only (CECILL-B: build and test, D-37).
scada_add_dependency_case(limited-licence-product LIST limited-licence-product
  EXPECT_ERROR "dependency 'alpha': licence 'CECILL-B' is allowed for scope build, test only, not 'product'")
scada_add_dependency_case(limited-licence-test LIST limited-licence-test
  CHECK_SCRIPT check_limited.cmake)
scada_add_dependency_case(bad-licence-scopes LIST empty
  ALLOWLIST bad-licence-scopes
  EXPECT_ERROR "\"licence_scopes\" of 'MIT': scope 'runtime' must be product, build or test.*\"licence_scopes\" of 'Unlisted-1.0': the licence is not allowed")
scada_add_dependency_case(limited-licence-build LIST limited-licence-build
  CHECK_SCRIPT check_limited.cmake)
scada_add_dependency_case(bad-commit LIST bad-commit
  EXPECT_ERROR "dependency 'alpha': the commit must be 40 hexadecimal characters in lower case")
scada_add_dependency_case(short-commit LIST short-commit
  EXPECT_ERROR "dependency 'alpha': the commit must be 40 hexadecimal characters in lower case")
add_test(NAME dependency-check-allowlist-has-no-gpl
  COMMAND "${CMAKE_COMMAND}" "-DALLOWLIST=${scada_real_allowlist}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/check_allowlist.cmake")
set_tests_properties(dependency-check-allowlist-has-no-gpl PROPERTIES
  LABELS unit TIMEOUT 60)

scada_add_dependency_case(fetched-but-unlisted LIST empty
  USES_VERSION_OF alpha
  EXPECT_ERROR "dependency 'alpha' is used by the build but is not in the dependency list")
scada_add_dependency_case(fetched-and-listed LIST listed USES_VERSION_OF alpha)

# Rejected: the list is malformed.
scada_add_dependency_case(missing-version LIST missing-version
  EXPECT_ERROR "entry 0: \"version\" is missing")
scada_add_dependency_case(misspelt-key LIST misspelt-key
  EXPECT_ERROR "entry 0: unknown key \"license\"")
scada_add_dependency_case(duplicate-name LIST duplicate
  EXPECT_ERROR "dependency 'alpha': listed more than once")
scada_add_dependency_case(bad-scope LIST bad-scope
  EXPECT_ERROR "scope 'runtime' must be product, build or test")
scada_add_dependency_case(malformed-json LIST malformed
  EXPECT_ERROR "the file is not valid JSON")
scada_add_dependency_case(future-schema LIST future-schema
  EXPECT_ERROR "the file has schema_version '2'")

# Tests of ScadaLinkCheck.cmake (D-190): a forbidden library linked through
# another, by its alias or its name, as `LINK_ONLY` or `BUILD_INTERFACE`,
# fails the configuration; so does a generator expression the check cannot
# read; one not linked does not. In LINK, "@<" stands for "$<", as above.
function(scada_add_link_case name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "LINK;EXPECT_ERROR" "")
  set(arguments
    "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/link_fixture"
    "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/link-${name}"
    "-DGENERATOR=${CMAKE_GENERATOR}"
    "-DMODULE_DIR=${PROJECT_SOURCE_DIR}/cmake"
    "-DLINK=${arg_LINK}")
  if(DEFINED arg_EXPECT_ERROR)
    list(APPEND arguments "-DEXPECT_ERROR=${arg_EXPECT_ERROR}")
  endif()
  add_test(NAME link-check-${name}
    COMMAND "${CMAKE_COMMAND}" ${arguments}
      -P "${CMAKE_CURRENT_SOURCE_DIR}/run_link_case.cmake")
  set_tests_properties(link-check-${name} PROPERTIES LABELS unit TIMEOUT 60)
endfunction()

scada_add_link_case(not-linked)
scada_add_link_case(linked-by-name LINK forbidden
  EXPECT_ERROR "target 'top' links 'forbidden', which it must not link")
scada_add_link_case(linked-by-alias LINK fixture::forbidden
  EXPECT_ERROR "target 'top' links 'forbidden', which it must not link")
scada_add_link_case(linked-link-only LINK "@<LINK_ONLY:forbidden>"
  EXPECT_ERROR "target 'top' links 'forbidden', which it must not link")
scada_add_link_case(linked-build-interface
  LINK "@<BUILD_INTERFACE:fixture::forbidden>"
  EXPECT_ERROR "target 'top' links 'forbidden', which it must not link")
scada_add_link_case(linked-nested
  LINK "@<LINK_ONLY:@<BUILD_INTERFACE:forbidden>>"
  EXPECT_ERROR "target 'top' links 'forbidden', which it must not link")
# An expression it cannot read fails closed, whatever it names.
scada_add_link_case(unreadable-expression LINK "@<@<CONFIG:Debug>:base>"
  EXPECT_ERROR "link check cannot read")

# Tests of ScadaDownload.cmake (D-206): a download checked by its hash, a
# file already there kept or replaced (and reported), the failures, a URL
# that never answers and a file of another hash, after their attempts,
# leaving nothing behind, two downloads into one file at once, and the
# disconnected mode.
function(scada_add_download_case name)
  add_test(NAME download-${name}
    COMMAND "${CMAKE_COMMAND}"
      "-DMODULE_DIR=${PROJECT_SOURCE_DIR}/cmake"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/download-${name}"
      "-DCASE=${name}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/run_download_case.cmake")
  set_tests_properties(download-${name} PROPERTIES LABELS unit TIMEOUT 60)
endfunction()

scada_add_download_case(ok)
scada_add_download_case(kept)
scada_add_download_case(replaced)
scada_add_download_case(missing)
scada_add_download_case(wrong)
scada_add_download_case(concurrent)
scada_add_download_case(disconnected)

# Tests of ScadaTestTimeout.cmake (decision D-270, #505): a test's TIMEOUT
# may lower its kind's CTest limit, never raise it. Each case runs the
# module with one KIND and TIMEOUT and expects the limit or the refusal
# (CMake wraps an error's lines, hence the `[ \n]+`).
function(scada_add_timeout_case name kind timeout expect)
  add_test(NAME test-timeout-${name}
    COMMAND "${CMAKE_COMMAND}"
      "-DMODULE_DIR=${PROJECT_SOURCE_DIR}/cmake"
      "-DKIND=${kind}" "-DTIMEOUT=${timeout}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/check_test_timeout.cmake")
  # The expected output decides, whatever the exit status: a refusal is a
  # configuration error, and a limit must be the one expected.
  set_tests_properties(test-timeout-${name} PROPERTIES
    LABELS unit TIMEOUT 60 PASS_REGULAR_EXPRESSION "${expect}")
endfunction()

scada_add_timeout_case(perf-default perf "" "limit 600\n")
scada_add_timeout_case(perf-lowered perf 480 "limit 480\n")
scada_add_timeout_case(perf-at-limit perf 600 "limit 600\n")
scada_add_timeout_case(unit-default unit "" "limit 60\n")
scada_add_timeout_case(integration-lowered integration 120 "limit 120\n")
scada_add_timeout_case(perf-raised perf 601
  "TIMEOUT '601' must be whole seconds, at most the perf[ \n]+limit of 600\n")
scada_add_timeout_case(unit-raised unit 61
  "TIMEOUT '61' must be whole seconds, at most the unit[ \n]+limit of 60\n")
scada_add_timeout_case(not-whole perf 1.5
  "TIMEOUT '1.5' must be whole seconds")
scada_add_timeout_case(zero perf 0 "TIMEOUT '0' must be whole seconds")
scada_add_timeout_case(unknown-kind bench "" "KIND must be unit, integration or perf, not 'bench'")

# The kernel's interface headers (D-345): listed apart, shown in the report,
# and refused when they are not the kernel's, carry another licence, are
# listed twice or have an unknown key.
scada_add_dependency_case(system-interfaces LIST system-interfaces
  SYSTEM_INTERFACES system-interfaces
  CHECK_SCRIPT check_system_interfaces.cmake)
scada_add_dependency_case(system-interface-not-kernel
  LIST system-interface-not-kernel
  SYSTEM_INTERFACES system-interface-not-kernel
  EXPECT_ERROR "system interface 0: 'sys/ioctl.h' is not a header of the kernel's interface")
scada_add_dependency_case(system-interface-licence
  LIST system-interface-licence
  SYSTEM_INTERFACES system-interface-licence
  EXPECT_ERROR "system interface 0: licence 'GPL-2.0-only' must be 'GPL-2.0 WITH Linux-syscall-note'")
scada_add_dependency_case(system-interface-twice
  LIST system-interface-twice
  SYSTEM_INTERFACES system-interface-twice
  EXPECT_ERROR "system interface 1: 'linux/gpio.h' is listed more than once")
scada_add_dependency_case(system-interface-unknown-key
  LIST system-interface-unknown-key
  SYSTEM_INTERFACES system-interface-unknown-key
  EXPECT_ERROR "system interface 0: unknown key \"version\"")

# Tests of gtest_shares_check.cmake (#678, D-413) on made-up CTest lists of
# a small executable: a sound split, a suite renamed beside one that still
# matches, an emulator before the program, and a test case in no test, in
# two, and a test that selects none. Under a second.
add_executable(scada-gtest-shares-fixture gtest_shares_fixture.cpp)
target_link_libraries(scada-gtest-shares-fixture PRIVATE GTest::gtest_main)
scada_target_defaults(scada-gtest-shares-fixture)
add_test(NAME scada-gtest-shares-check-test
  COMMAND "${CMAKE_COMMAND}"
    "-DCHECKER=${PROJECT_SOURCE_DIR}/cmake/gtest_shares_check.cmake"
    "-DFIXTURE=$<TARGET_FILE:scada-gtest-shares-fixture>"
    "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/gtest-shares-check"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/gtest_shares_check_test.cmake")
set_tests_properties(scada-gtest-shares-check-test PROPERTIES
  LABELS unit TIMEOUT 60)
