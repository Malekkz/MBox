# scada-io's kernel setting (D-357, D-414; the product owner's decision of
# 2026-12-31 on 107-e2's Q6), in script mode on copies of the staged tree.
# The tree ships it under usr/share/scada/sysctl.d/ and applies nothing; the
# option SCADA_INSTALL_SYSCTL, off by default, installs it into SYSCTLDIR
# instead, for image builders. CI builds no tree with the option on; this
# is its test:
# - the staged tree (option off) passes the layout check with SYSCTL off and
#   fails it with SYSCTL on;
# - the file moved into SYSCTLDIR passes with SYSCTL on, fails with it off;
# - the file in both places, or in neither, fails with either.
# The other variables are check_layout's.

cmake_policy(VERSION 3.21)
set(shipped "usr/share/scada/sysctl.d/50-scada-io.conf")
set(applied "${SYSCTLDIR}/50-scada-io.conf")
if(NOT EXISTS "${STAGE}/${shipped}")
  message(FATAL_ERROR "the staged tree has no ${shipped}: built with SCADA_INSTALL_SYSCTL on?")
endif()

function(check_tree label sysctl expect_pass)
  execute_process(
    COMMAND "${CMAKE_COMMAND}"
      "-DSTAGE=${COPY}" "-DBINDIR=${BINDIR}" "-DLIBEXECDIR=${LIBEXECDIR}"
      "-DUNITDIR=${UNITDIR}" "-DSYSUSERSDIR=${SYSUSERSDIR}"
      "-DTMPFILESDIR=${TMPFILESDIR}" "-DPRESETDIR=${PRESETDIR}"
      "-DSERIAL_GROUP=${SERIAL_GROUP}"
      "-DUNITS=${UNITS}" "-DONESHOT_UNITS=${ONESHOT_UNITS}"
      "-DIO_MEMLOCK=${IO_MEMLOCK}" "-DNOFILE_FLOOR=${NOFILE_FLOOR}"
      "-DIO_LOG_INTERVAL=${IO_LOG_INTERVAL}" "-DIO_LOG_BURST=${IO_LOG_BURST}"
      "-DSYSCTL=${sysctl}" "-DSYSCTLDIR=${SYSCTLDIR}"
      "-DGPIO_GROUP=${GPIO_GROUP}" "-DIIO_GROUP=${IIO_GROUP}"
      -P "${CMAKE_CURRENT_LIST_DIR}/check_layout.cmake"
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE output)
  if(expect_pass AND NOT result EQUAL 0)
    message(SEND_ERROR "${label}, SYSCTL=${sysctl}: the layout check failed:\n${output}")
  elseif(NOT expect_pass AND result EQUAL 0)
    message(SEND_ERROR "${label}, SYSCTL=${sysctl}: the layout check passed it")
  endif()
endfunction()

file(REMOVE_RECURSE "${COPY}")
file(COPY "${STAGE}/" DESTINATION "${COPY}")
check_tree("shipped for the integrator" OFF TRUE)
check_tree("shipped for the integrator" ON FALSE)

get_filename_component(applied_dir "${COPY}/${applied}" DIRECTORY)
file(MAKE_DIRECTORY "${applied_dir}")
file(COPY_FILE "${COPY}/${shipped}" "${COPY}/${applied}")
check_tree("in both places" OFF FALSE)
check_tree("in both places" ON FALSE)

file(REMOVE "${COPY}/${shipped}")
check_tree("applied at boot" ON TRUE)
check_tree("applied at boot" OFF FALSE)

file(REMOVE "${COPY}/${applied}")
check_tree("in neither place" ON FALSE)
check_tree("in neither place" OFF FALSE)
file(REMOVE_RECURSE "${COPY}")
