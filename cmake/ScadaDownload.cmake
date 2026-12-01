# Downloads a file of a known hash, retrying from its original URL.
#
#   scada_download(URL <url> FILE <path> SHA256 <hex>
#                  [ATTEMPTS <n>] [FIRST_DELAY <seconds>])
#
# A file already at FILE with the hash is kept, and nothing is downloaded.
# Otherwise each attempt downloads URL to FILE.part and checks the hash.
# Any HTTP status of 400 or above, a non-standard one included, is a
# failure: CMake's download treats it as curl's error 22. The partial file
# is removed and the attempt is repeated from URL itself, never from a
# redirect it gave. A GitHub release asset redirects to a signed URL whose
# token expires, and an expired one answers with the non-standard status
# 618; a new request to the release URL issues a fresh token. Between
# attempts it waits FIRST_DELAY seconds (default 2), doubling each time;
# ATTEMPTS defaults to 5. After the last attempt the configuration stops
# with every attempt's error. Only FILE is written on success, so an
# interrupted download never leaves a file that looks complete.
function(scada_download)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "URL;FILE;SHA256;ATTEMPTS;FIRST_DELAY" "")
  foreach(required IN ITEMS URL FILE SHA256)
    if(NOT DEFINED arg_${required})
      message(FATAL_ERROR "scada_download: ${required} is required")
    endif()
  endforeach()
  if(NOT DEFINED arg_ATTEMPTS)
    set(arg_ATTEMPTS 5)
  endif()
  if(NOT DEFINED arg_FIRST_DELAY)
    set(arg_FIRST_DELAY 2)
  endif()
  string(TOLOWER "${arg_SHA256}" expected)
  if(EXISTS "${arg_FILE}")
    file(SHA256 "${arg_FILE}" found)
    if(found STREQUAL expected)
      return()
    endif()
    file(REMOVE "${arg_FILE}")
  endif()
  set(partial "${arg_FILE}.part")
  set(delay ${arg_FIRST_DELAY})
  set(errors "")
  foreach(attempt RANGE 1 ${arg_ATTEMPTS})
    file(REMOVE "${partial}")
    file(DOWNLOAD "${arg_URL}" "${partial}" STATUS status TLS_VERIFY ON)
    list(GET status 0 code)
    list(GET status 1 reason)
    if(code EQUAL 0)
      file(SHA256 "${partial}" found)
      if(found STREQUAL expected)
        file(RENAME "${partial}" "${arg_FILE}")
        return()
      endif()
      set(reason "SHA256 ${found}, expected ${expected}")
    endif()
    file(REMOVE "${partial}")
    string(APPEND errors "\n  attempt ${attempt}: ${reason}")
    message(STATUS "Downloading ${arg_URL}: attempt ${attempt} of "
      "${arg_ATTEMPTS} failed: ${reason}")
    if(attempt LESS arg_ATTEMPTS AND delay GREATER 0)
      execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep ${delay})
      math(EXPR delay "${delay} * 2")
    endif()
  endforeach()
  message(FATAL_ERROR "Could not download ${arg_URL} to ${arg_FILE} in "
    "${arg_ATTEMPTS} attempts:${errors}")
endfunction()
