# A test-only switch must not reach a production program (D-410): the
# option that assumes realtime for the slow-call rule of driver interface
# 13.1 is parsed by scada-drv-scan-test alone. The check reads the
# program's text for the option's name; EXPECT_PRESENT runs it on the test
# program, so that a check that cannot see the name fails too.
#   cmake -DPROGRAM=<file> [-DEXPECT_PRESENT=ON] -P test_only_option_check.cmake
set(option "assume-realtime")
file(STRINGS "${PROGRAM}" found REGEX "${option}")
if(EXPECT_PRESENT)
  if(found STREQUAL "")
    message(FATAL_ERROR "${PROGRAM} names no ${option}: the check sees "
      "nothing (D-410)")
  endif()
elseif(NOT found STREQUAL "")
  message(FATAL_ERROR "${PROGRAM} names ${option}, a test-only switch "
    "(D-410)")
endif()
