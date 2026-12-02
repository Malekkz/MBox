# One case of scada_download (ScadaDownload.cmake, D-206), with file://
# URLs so that it needs no network.
#
#   cmake -DMODULE_DIR=... -DWORK_DIR=... -DCASE=<name> -P run_download_case.cmake
#
# ok            the file is downloaded and checked;
# kept          a file already there with the hash is kept, nothing
#               downloaded;
# replaced      a file already there with another hash is reported and
#               downloaded again;
# missing       a URL that never answers fails after its attempts;
# wrong         a file of another hash fails, and nothing is left behind;
# concurrent    two processes that download into the same file at once
#               both succeed (configures sharing SCADA_DOWNLOAD_DIR);
# disconnected  with FETCHCONTENT_FULLY_DISCONNECTED nothing is downloaded:
#               a file there is used, a missing one stops with a message.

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

# Fails unless the file at `target` is the source and no partial file is
# left next to it.
function(expect_target_is_source)
  if(NOT EXISTS "${target}")
    message(FATAL_ERROR "no file at ${target}")
  endif()
  file(SHA256 "${target}" got)
  if(NOT got STREQUAL hash)
    message(FATAL_ERROR "the file at ${target} is not the source")
  endif()
  expect_no_partial()
endfunction()

function(expect_no_partial)
  file(GLOB partials "${WORK_DIR}/out/*.part")
  if(partials)
    message(FATAL_ERROR "partial files are left: ${partials}")
  endif()
endfunction()

# Writes a script that downloads `url` into `target` with `sha256`, after
# `prelude`, `repeat` times, and runs it in a child CMake as a configure
# would; `result` and `output` receive its exit and its output.
function(run_child url sha256 attempts prelude repeat result output)
  set(inner "${WORK_DIR}/inner.cmake")
  file(WRITE "${inner}"
    "cmake_minimum_required(VERSION 3.21)\n"
    "include(\"${MODULE_DIR}/ScadaDownload.cmake\")\n"
    "${prelude}\n"
    "foreach(round RANGE 1 ${repeat})\n"
    "  scada_download(URL \"${url}\" FILE \"${target}\" SHA256 ${sha256}\n"
    "    ATTEMPTS ${attempts} FIRST_DELAY 0)\n"
    "endforeach()\n")
  execute_process(COMMAND "${CMAKE_COMMAND}" -P "${inner}"
    RESULT_VARIABLE code OUTPUT_VARIABLE text ERROR_VARIABLE text)
  set(${result} "${code}" PARENT_SCOPE)
  set(${output} "${text}" PARENT_SCOPE)
endfunction()

# `text` with every run of whitespace made one space, in `out`. CMake wraps
# a message at about 80 columns, so where a line breaks depends on how long
# the paths in it are, and so on where the build tree is (D-206): patterns
# are matched against the flattened text.
function(flatten text out)
  string(REGEX REPLACE "[ \t\r\n]+" " " flat "${text}")
  set(${out} "${flat}" PARENT_SCOPE)
endfunction()

# A download that must fail, in a child CMake: it fails with `pattern`, and
# leaves no file and no partial file behind.
function(expect_failure url sha256 attempts prelude pattern)
  run_child("${url}" ${sha256} ${attempts} "${prelude}" 1 result output)
  if(result EQUAL 0)
    message(FATAL_ERROR "the download succeeded but had to fail\n${output}")
  endif()
  flatten("${output}" flat)
  if(NOT flat MATCHES "${pattern}")
    message(FATAL_ERROR "the download failed without '${pattern}'\n${output}")
  endif()
  if(EXISTS "${target}")
    message(FATAL_ERROR "a failed download left ${target}")
  endif()
  expect_no_partial()
endfunction()

if(CASE STREQUAL "ok")
  scada_download(URL "file://${source}" FILE "${target}" SHA256 ${hash}
    FIRST_DELAY 0)
  expect_target_is_source()
elseif(CASE STREQUAL "kept")
  file(MAKE_DIRECTORY "${WORK_DIR}/out")
  file(COPY_FILE "${source}" "${target}")
  # A URL that fails: the file must be kept without a download.
  scada_download(URL "${missing_url}" FILE "${target}" SHA256 ${hash}
    ATTEMPTS 1 FIRST_DELAY 0)
  expect_target_is_source()
elseif(CASE STREQUAL "replaced")
  file(WRITE "${target}" "stale\n")
  run_child("file://${source}" ${hash} 5 "" 1 result output)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "the download failed\n${output}")
  endif()
  flatten("${output}" flat)
  if(NOT flat MATCHES "target.txt has SHA256 [0-9a-f]+, expected ${hash}: replacing it")
    message(FATAL_ERROR "the stale file was replaced silently\n${output}")
  endif()
  expect_target_is_source()
elseif(CASE STREQUAL "missing")
  expect_failure("${missing_url}" ${hash} 3 ""
    "in 3 attempts:.*attempt 1: .*attempt 2: .*attempt 3: ")
elseif(CASE STREQUAL "wrong")
  string(REPEAT "0" 64 other)
  expect_failure("file://${source}" ${other} 2 ""
    "in 2 attempts:.*attempt 2: SHA256 ${hash}, expected ${other}")
elseif(CASE STREQUAL "concurrent")
  # A source large enough that two downloads overlap, and two processes that
  # each download it 40 times into the same file. Each round first puts a
  # stale file in its place, renamed atomically as a configure replaces it,
  # so that every round downloads; the file is never removed, as no
  # configure removes it. With one partial name shared, one process removes
  # or renames the other's partial file and an attempt fails.
  string(REPEAT "scada download fixture, concurrent\n" 60000 large)
  file(WRITE "${source}" "${large}")
  file(SHA256 "${source}" hash)
  set(inner "${WORK_DIR}/concurrent.cmake")
  file(WRITE "${inner}"
    "cmake_minimum_required(VERSION 3.21)\n"
    "include(\"${MODULE_DIR}/ScadaDownload.cmake\")\n"
    "foreach(round RANGE 1 40)\n"
    "  string(RANDOM LENGTH 12 stale)\n"
    "  file(WRITE \"${target}.\${stale}.stale\" \"stale\\n\")\n"
    "  file(RENAME \"${target}.\${stale}.stale\" \"${target}\")\n"
    "  scada_download(URL \"file://${source}\" FILE \"${target}\"\n"
    "    SHA256 ${hash} ATTEMPTS 1 FIRST_DELAY 0)\n"
    "endforeach()\n")
  # The commands of one execute_process run at the same time, as a pipeline:
  # the first's output goes to the second, which never reads it, so both
  # print errors only (stderr), or the first could die of SIGPIPE.
  execute_process(
    COMMAND "${CMAKE_COMMAND}" --log-level=ERROR -P "${inner}"
    COMMAND "${CMAKE_COMMAND}" --log-level=ERROR -P "${inner}"
    RESULTS_VARIABLE results OUTPUT_VARIABLE output ERROR_VARIABLE output)
  if(NOT results STREQUAL "0;0")
    message(FATAL_ERROR "a concurrent download failed: ${results}\n${output}")
  endif()
  expect_no_partial()
elseif(CASE STREQUAL "disconnected")
  expect_failure("file://${source}" ${hash} 1
    "set(FETCHCONTENT_FULLY_DISCONNECTED ON)"
    "FETCHCONTENT_FULLY_DISCONNECTED[ \t\n]+forbids[ \t\n]+downloading")
  file(MAKE_DIRECTORY "${WORK_DIR}/out")
  file(COPY_FILE "${source}" "${target}")
  run_child("${missing_url}" ${hash} 1 "set(FETCHCONTENT_FULLY_DISCONNECTED ON)"
    1 result output)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "a file there was not used\n${output}")
  endif()
  expect_target_is_source()
else()
  message(FATAL_ERROR "no case ${CASE}")
endif()
