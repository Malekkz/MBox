# The serial device group option (#106, slice r-3c; D-288) in script mode.
# 1. scada_serial_group_problem takes portable group names and refuses the
#    rest.
# 2. A copy of the staged tree at STAGE with the drop-in rendered for a test
#    group passes check_layout.cmake with that group, and fails it without
#    one, with another group, with a second setting and without the file.
# SERIAL_GROUP is the build's own option: the copy starts without the
# drop-in whatever the build set. The other variables are check_layout's.

cmake_policy(VERSION 3.21)
include("${MODULE}")

set(failures 0)
macro(fail text)
  message(SEND_ERROR "${text}")
  math(EXPR failures "${failures} + 1")
endmacro()

# 1. The names.
foreach(good IN ITEMS a _a scada-test-serial a0_- abcdefghijklmnopqrstuvwxyz01234)
  scada_serial_group_problem("${good}" problem)
  if(problem)
    fail("refused the good name '${good}': ${problem}")
  endif()
endforeach()
set(newline "a\nb")
foreach(bad IN ITEMS "" "a b" "a=b" "0a" "-a" "A" "a;b" "a/b"
    abcdefghijklmnopqrstuvwxyz012345)
  scada_serial_group_problem("${bad}" problem)
  if(NOT problem)
    fail("took the bad name '${bad}'")
  endif()
endforeach()
scada_serial_group_problem("${newline}" problem)
if(NOT problem)
  fail("took a name with a newline")
endif()

# 2. The tree.
set(group scada-test-serial)
set(dropin "${UNITDIR}/scada-drv-.service.d/serial.conf")
function(check_tree label group_given expect_pass)
  execute_process(
    COMMAND "${CMAKE_COMMAND}"
      "-DSTAGE=${COPY}" "-DBINDIR=${BINDIR}" "-DLIBEXECDIR=${LIBEXECDIR}"
      "-DUNITDIR=${UNITDIR}" "-DSYSUSERSDIR=${SYSUSERSDIR}"
      "-DTMPFILESDIR=${TMPFILESDIR}" "-DPRESETDIR=${PRESETDIR}"
      "-DSERIAL_GROUP=${group_given}"
      "-DUNITS=${UNITS}" "-DONESHOT_UNITS=${ONESHOT_UNITS}"
      "-DIO_MEMLOCK=${IO_MEMLOCK}" "-DNOFILE_FLOOR=${NOFILE_FLOOR}"
      "-DIO_LOG_INTERVAL=${IO_LOG_INTERVAL}" "-DIO_LOG_BURST=${IO_LOG_BURST}"
      "-DSYSCTL=${SYSCTL}" "-DSYSCTLDIR=${SYSCTLDIR}"
      "-DGPIO_GROUP=${GPIO_GROUP}" "-DIIO_GROUP=${IIO_GROUP}"
      -P "${CMAKE_CURRENT_LIST_DIR}/check_layout.cmake"
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE output)
  if(expect_pass AND NOT result EQUAL 0)
    message(SEND_ERROR "${label}: the layout check failed:\n${output}")
  elseif(NOT expect_pass AND result EQUAL 0)
    message(SEND_ERROR "${label}: the layout check passed it")
  endif()
endfunction()

file(REMOVE_RECURSE "${COPY}")
file(COPY "${STAGE}/" DESTINATION "${COPY}")
file(REMOVE "${COPY}/${dropin}")
check_tree("no option, no drop-in" "" TRUE)
check_tree("the option, no drop-in" "${group}" FALSE)
scada_serial_group_dropin("${group}" "${TEMPLATE}" "${COPY}/${dropin}")
check_tree("the option and its drop-in" "${group}" TRUE)
check_tree("a drop-in without the option" "" FALSE)
check_tree("a drop-in of another group" "scada-other" FALSE)
file(APPEND "${COPY}/${dropin}" "SupplementaryGroups=root\n")
check_tree("a drop-in with a second setting" "${group}" FALSE)
file(REMOVE_RECURSE "${COPY}")
if(failures GREATER 0)
  message(FATAL_ERROR "${failures} name checks failed")
endif()
