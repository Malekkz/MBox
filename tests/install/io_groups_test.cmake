# scada-io's device groups (#107 107-e2b; the committee's ruling on 107-e2's
# Q4), in script mode on a copy of the staged tree, as the serial group's
# test (serial_group_test.cmake):
# 1. the name check refuses what the serial group's refuses;
# 2. a tree with gpio-group.conf and iio-group.conf rendered for test groups
#    passes the layout check with both groups given, and fails it with
#    either left out or another name given;
# 3. a tree with one rendered passes with that one only.
# MODULE is cmake/ScadaSerialGroup.cmake, TEMPLATE_DIR the drop-ins'
# directory; the other variables are check_layout's.

cmake_policy(VERSION 3.21)
include("${MODULE}")

# 1. The names, each refusal in a process of its own (a FATAL_ERROR).
foreach(pair IN ITEMS "gpio|TRUE" "scada_io-1|TRUE" "Gpio|FALSE" "1gpio|FALSE"
                      "-gpio|FALSE" "gp io|FALSE" "gpio=x|FALSE"
                      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa|FALSE" "|FALSE")
  string(REPLACE "|" ";" pair "${pair}")
  list(GET pair 0 name)
  list(LENGTH pair count)
  if(count EQUAL 1)
    set(taken "${name}")
    set(name "")
  else()
    list(GET pair 1 taken)
  endif()
  set(script "${COPY}-name.cmake")
  file(WRITE "${script}"
    "include(\"${MODULE}\")\n"
    "scada_device_group_dropin(SCADA_GPIO_GROUP \"${name}\" \"${TEMPLATE_DIR}/gpio-group.conf.in\" \"${COPY}-name.conf\")\n")
  execute_process(COMMAND "${CMAKE_COMMAND}" -P "${script}"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
  file(REMOVE "${script}" "${COPY}-name.conf")
  if(taken AND NOT result EQUAL 0)
    message(SEND_ERROR "the group name '${name}' was refused:\n${output}")
  elseif(NOT taken AND result EQUAL 0)
    message(SEND_ERROR "the group name '${name}' was taken")
  elseif(NOT taken AND NOT output MATCHES "SCADA_GPIO_GROUP=")
    message(SEND_ERROR "the refusal of '${name}' does not name the option:\n${output}")
  endif()
endforeach()

function(check_tree label gpio iio expect_pass)
  execute_process(
    COMMAND "${CMAKE_COMMAND}"
      "-DSTAGE=${COPY}" "-DBINDIR=${BINDIR}" "-DLIBEXECDIR=${LIBEXECDIR}"
      "-DUNITDIR=${UNITDIR}" "-DSYSUSERSDIR=${SYSUSERSDIR}"
      "-DTMPFILESDIR=${TMPFILESDIR}" "-DPRESETDIR=${PRESETDIR}"
      "-DSERIAL_GROUP=${SERIAL_GROUP}"
      "-DUNITS=${UNITS}" "-DONESHOT_UNITS=${ONESHOT_UNITS}"
      "-DIO_MEMLOCK=${IO_MEMLOCK}" "-DNOFILE_FLOOR=${NOFILE_FLOOR}"
      "-DIO_LOG_INTERVAL=${IO_LOG_INTERVAL}" "-DIO_LOG_BURST=${IO_LOG_BURST}"
      "-DSYSCTL=${SYSCTL}" "-DSYSCTLDIR=${SYSCTLDIR}"
      "-DGPIO_GROUP=${gpio}" "-DIIO_GROUP=${iio}"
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

# 2. Both rendered.
set(dropins "${COPY}/${UNITDIR}/scada-io.service.d")
file(REMOVE_RECURSE "${COPY}")
file(COPY "${STAGE}/" DESTINATION "${COPY}")
check_tree("the staged tree, no group" "" "" TRUE)
scada_device_group_dropin(SCADA_GPIO_GROUP scada-test-gpio
  "${TEMPLATE_DIR}/gpio-group.conf.in" "${dropins}/gpio-group.conf")
scada_device_group_dropin(SCADA_IIO_GROUP scada-test-iio
  "${TEMPLATE_DIR}/iio-group.conf.in" "${dropins}/iio-group.conf")
check_tree("both groups" scada-test-gpio scada-test-iio TRUE)
check_tree("the gpio group not given" "" scada-test-iio FALSE)
check_tree("the iio group not given" scada-test-gpio "" FALSE)
check_tree("another gpio group" other scada-test-iio FALSE)
check_tree("the groups swapped" scada-test-iio scada-test-gpio FALSE)

# 3. One rendered.
file(REMOVE "${dropins}/gpio-group.conf")
check_tree("the iio group only" "" scada-test-iio TRUE)
check_tree("the iio group only, a gpio group given" scada-test-gpio scada-test-iio FALSE)
file(REMOVE_RECURSE "${COPY}")
