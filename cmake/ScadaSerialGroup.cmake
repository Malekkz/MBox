# The install-time serial device group (#106, slice r-3c; the owner's
# ruling (b) of 2026-12-14, D-288). SCADA_SERIAL_GROUP names the group that
# owns the target's serial devices; when it is set, every driver unit
# scada-drv-<protocol>.service gets it as a supplementary group through the
# drop-in scada-drv-.service.d/serial.conf. Empty, the default: no drop-in,
# and a driver opens only the ports its own user and groups may open. No
# group name is written here or anywhere in the build: the target's own.

# Sets `out` to why `group` is not a group name a unit may carry, or to ""
# when it is one: a portable name, lower-case letters, digits, `_` and `-`,
# not starting with a digit or `-`, at most 31 characters. The name goes
# into a unit file, so nothing else (a space, `=`, a newline) may pass.
function(scada_serial_group_problem group out)
  string(LENGTH "${group}" length)
  if(length EQUAL 0)
    set(${out} "the group name is empty" PARENT_SCOPE)
  elseif(length GREATER 31)
    set(${out} "the group name is longer than 31 characters" PARENT_SCOPE)
  elseif(NOT group MATCHES "^[a-z_][a-z0-9_-]*$")
    set(${out}
      "the group name is not lower-case letters, digits, '_' and '-', starting with a letter or '_'"
      PARENT_SCOPE)
  else()
    set(${out} "" PARENT_SCOPE)
  endif()
endfunction()

# Writes the drop-in for `group` to `out_file` from the template
# deploy/systemd/scada-drv-.service.d/serial.conf.in; fails on a group
# scada_serial_group_problem refuses.
function(scada_serial_group_dropin group template out_file)
  scada_serial_group_problem("${group}" problem)
  if(problem)
    message(FATAL_ERROR "SCADA_SERIAL_GROUP=\"${group}\": ${problem}")
  endif()
  set(SCADA_SERIAL_GROUP "${group}")
  configure_file("${template}" "${out_file}" @ONLY)
endfunction()

# The device groups of scada-io (#107 107-e2b; the committee's ruling on
# 107-e2's Q4): SCADA_GPIO_GROUP and SCADA_IIO_GROUP name the groups that own
# the target's GPIO character devices (/dev/gpiochip*) and IIO devices; when
# one is set, scada-io.service gets it as a supplementary group through its
# own drop-in. The same name rule as the serial group's.
# Writes the drop-in for `group` to `out_file` from `template`, whose
# @SCADA_IO_DEVICE_GROUP@ it fills; `option` names the option in a refusal.
function(scada_device_group_dropin option group template out_file)
  scada_serial_group_problem("${group}" problem)
  if(problem)
    message(FATAL_ERROR "${option}=\"${group}\": ${problem}")
  endif()
  set(SCADA_IO_DEVICE_GROUP "${group}")
  configure_file("${template}" "${out_file}" @ONLY)
endfunction()
