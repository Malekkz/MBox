# A negative case of check_layout.cmake: copies the staged tree at STAGE to
# COPY, edits one file in it, and fails unless check_layout.cmake then
# fails. FILE is relative to the tree; the edit is DELETE (a regular
# expression: matching lines are removed) or APPEND (a line added at the
# end). The other variables are passed on to check_layout.cmake as given.

if(NOT STAGE OR NOT COPY OR NOT FILE OR (NOT DELETE AND NOT APPEND))
  message(FATAL_ERROR "check_layout_rejects: bad arguments")
endif()
file(REMOVE_RECURSE "${COPY}")
file(COPY "${STAGE}/" DESTINATION "${COPY}")
set(path "${COPY}/${FILE}")
if(NOT EXISTS "${path}")
  message(FATAL_ERROR "check_layout_rejects: no file ${FILE} to edit")
endif()
file(STRINGS "${path}" lines)
set(edited "")
set(removed 0)
foreach(line IN LISTS lines)
  if(DELETE AND line MATCHES "${DELETE}")
    math(EXPR removed "${removed} + 1")
  else()
    string(APPEND edited "${line}\n")
  endif()
endforeach()
if(DELETE AND removed EQUAL 0)
  message(FATAL_ERROR "check_layout_rejects: nothing in ${FILE} matches ${DELETE}")
endif()
if(APPEND)
  string(APPEND edited "${APPEND}\n")
endif()
file(WRITE "${path}" "${edited}")

execute_process(
  COMMAND "${CMAKE_COMMAND}"
    "-DSTAGE=${COPY}" "-DBINDIR=${BINDIR}" "-DLIBEXECDIR=${LIBEXECDIR}"
    "-DUNITDIR=${UNITDIR}" "-DSYSUSERSDIR=${SYSUSERSDIR}"
    "-DTMPFILESDIR=${TMPFILESDIR}" "-DPRESETDIR=${PRESETDIR}"
    "-DUNITS=${UNITS}" "-DONESHOT_UNITS=${ONESHOT_UNITS}"
    -P "${CMAKE_CURRENT_LIST_DIR}/check_layout.cmake"
  RESULT_VARIABLE result
  OUTPUT_VARIABLE output
  ERROR_VARIABLE output)
file(REMOVE_RECURSE "${COPY}")
if(result EQUAL 0)
  message(FATAL_ERROR
    "check_layout.cmake passed a tree with ${FILE} edited:\n${output}")
endif()
message(STATUS "rejected as it must be:\n${output}")
