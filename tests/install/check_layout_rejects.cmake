# A negative case of check_layout.cmake: copies the staged tree at STAGE to
# COPY, changes one thing, and fails unless check_layout.cmake then fails.
# The change is one of:
# - DELETE: a regular expression; the matching lines of FILE are removed;
# - APPEND: a line added at the end of FILE; `<semicolon>` in it stands for
#   `;`, which a CMake list cannot carry;
# - REMOVE: FILE itself is removed (any value);
# - CREATE: FILE, which must not exist, is created holding this line;
# - CHMOD: FILE's mode is set to this octal mode (`chmod`, POSIX);
# - DROP_UNIT: the unit of that name is left out of UNITS, the tree as it
#   is (FILE is not used).
# DELETE and APPEND may be given together: the lines are removed, then the
# line added. FILE is relative to the tree. The other variables are passed
# on to check_layout.cmake as given.

if(NOT STAGE OR NOT COPY OR
   (NOT DROP_UNIT AND (NOT FILE OR
     (NOT DELETE AND NOT APPEND AND NOT REMOVE AND NOT CREATE AND
      NOT CHMOD))))
  message(FATAL_ERROR "check_layout_rejects: bad arguments")
endif()
file(REMOVE_RECURSE "${COPY}")
file(COPY "${STAGE}/" DESTINATION "${COPY}")
set(units "${UNITS}")
if(DROP_UNIT)
  list(FIND units "${DROP_UNIT}" found)
  if(found EQUAL -1)
    message(FATAL_ERROR "check_layout_rejects: no unit ${DROP_UNIT} in UNITS")
  endif()
  list(REMOVE_ITEM units "${DROP_UNIT}")
  set(FILE "the unit list")
endif()
set(path "${COPY}/${FILE}")
if(CREATE)
  if(EXISTS "${path}")
    message(FATAL_ERROR "check_layout_rejects: ${FILE} exists already")
  endif()
  file(WRITE "${path}" "${CREATE}\n")
elseif(NOT DROP_UNIT AND NOT EXISTS "${path}")
  message(FATAL_ERROR "check_layout_rejects: no file ${FILE} to edit")
endif()
if(CHMOD)
  execute_process(COMMAND chmod "${CHMOD}" "${path}" RESULT_VARIABLE chmod_result)
  if(NOT chmod_result EQUAL 0)
    message(FATAL_ERROR "check_layout_rejects: chmod ${CHMOD} ${FILE} failed")
  endif()
endif()
if(DROP_UNIT OR CREATE OR CHMOD)
  set(lines "")
elseif(REMOVE)
  file(REMOVE "${path}")
  set(lines "")
else()
  file(STRINGS "${path}" lines)
endif()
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
  string(REPLACE "<semicolon>" ";" appended "${APPEND}")
  string(APPEND edited "${appended}\n")
endif()
if(DELETE OR APPEND)
  file(WRITE "${path}" "${edited}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}"
    "-DSTAGE=${COPY}" "-DBINDIR=${BINDIR}" "-DLIBEXECDIR=${LIBEXECDIR}"
    "-DUNITDIR=${UNITDIR}" "-DSYSUSERSDIR=${SYSUSERSDIR}"
    "-DTMPFILESDIR=${TMPFILESDIR}" "-DPRESETDIR=${PRESETDIR}"
    "-DSERIAL_GROUP=${SERIAL_GROUP}"
    "-DUNITS=${units}" "-DONESHOT_UNITS=${ONESHOT_UNITS}"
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
