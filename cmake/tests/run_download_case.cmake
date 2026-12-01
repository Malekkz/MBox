# One case of scada_download (ScadaDownload.cmake, D-205), with file://
# URLs so that it needs no network.
#
#   cmake -DMODULE_DIR=... -DWORK_DIR=... -DCASE=<name> -P run_download_case.cmake
#
# ok        the file is downloaded and checked;
# kept      a file already there with the hash is kept, nothing downloaded;
# replaced  a file already there with another hash is downloaded again;
# missing   a URL that never answers fails after its attempts;
# wrong     a file of another hash fails, and nothing is left behind.

# The project's policies, as in a configuration (script mode has the old
# ones otherwise).
cmake_minimum_required(VERSION 3.21)

include("${MODULE_DIR}/ScadaDownload.cmake")

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
set(source "${WORK_DIR}/source.txt")
set(target "${WORK_DIR}/out/target.txt")
file(WRITE "${source}" "scada download fixture\n")
file(SHA256 "${source}" hash)
set(missing_url "file://${WORK_DIR}/no-such-file")

function(expect_target_is_source)
  if(NOT EXISTS "${target}")
    message(FATAL_ERROR "no file at ${target}")
  endif()
  file(SHA256 "${target}" got)
  if(NOT got STREQUAL hash)
    message(FATAL_ERROR "the file at ${target} is not the source")
  endif()
  if(EXISTS "${target}.part")
    message(FATAL_ERROR "a partial file is left at ${target}.part")
  endif()
endfunction()

# Runs a download that must fail in a child CMake, as the configuration
# would stop: it fails with `pattern`, and leaves no file and no partial
# file behind.
function(expect_failure url sha256 attempts pattern)
  set(inner "${WORK_DIR}/inner.cmake")
  file(WRITE "${inner}"
    "cmake_minimum_required(VERSION 3.21)\n"
    "include(\"${MODULE_DIR}/ScadaDownload.cmake\")\n"
    "scada_download(URL \"${url}\" FILE \"${target}\" SHA256 ${sha256}\n"
    "  ATTEMPTS ${attempts} FIRST_DELAY 0)\n")
  execute_process(COMMAND "${CMAKE_COMMAND}" -P "${inner}"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
  if(result EQUAL 0)
    message(FATAL_ERROR "the download succeeded but had to fail\n${output}")
  endif()
  if(NOT output MATCHES "${pattern}")
    message(FATAL_ERROR "the download failed without '${pattern}'\n${output}")
  endif()
  if(EXISTS "${target}" OR EXISTS "${target}.part")
    message(FATAL_ERROR "a failed download left a file behind")
  endif()
endfunction()

if(CASE STREQUAL "ok")
  scada_download(URL "file://${source}" FILE "${target}" SHA256 ${hash}
    FIRST_DELAY 0)
  expect_target_is_source()
elseif(CASE STREQUAL "kept")
  file(COPY_FILE "${source}" "${WORK_DIR}/copy.txt")
  file(MAKE_DIRECTORY "${WORK_DIR}/out")
  file(RENAME "${WORK_DIR}/copy.txt" "${target}")
  # A URL that fails: the file must be kept without a download.
  scada_download(URL "${missing_url}" FILE "${target}" SHA256 ${hash}
    ATTEMPTS 1 FIRST_DELAY 0)
  expect_target_is_source()
elseif(CASE STREQUAL "replaced")
  file(WRITE "${target}" "stale\n")
  scada_download(URL "file://${source}" FILE "${target}" SHA256 ${hash}
    FIRST_DELAY 0)
  expect_target_is_source()
elseif(CASE STREQUAL "missing")
  expect_failure("${missing_url}" ${hash} 3
    "in 3 attempts:.*attempt 1: .*attempt 2: .*attempt 3: ")
elseif(CASE STREQUAL "wrong")
  string(REPEAT "0" 64 other)
  expect_failure("file://${source}" ${other} 2
    "in 2 attempts:.*attempt 2: SHA256 ${hash}, expected ${other}")
else()
  message(FATAL_ERROR "no case ${CASE}")
endif()
