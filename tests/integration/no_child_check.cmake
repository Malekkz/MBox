# scada-io starts no other process (D-354): a child would share the open
# file descriptions of its lines and of the simulator's lock, and could hold
# them after scada-io died, against the stop step. So the executable must
# refer to no function that forks or spawns.
# The tag library makes futex calls through syscall(), so that one is
# allowed, and the sources must name no such call by its number.
#   cmake -DNM=<nm> -DPROGRAM=<file> -DSOURCE_DIR=<repository>
#     -P no_child_check.cmake
execute_process(COMMAND "${NM}" -D --undefined-only "${PROGRAM}"
  OUTPUT_VARIABLE symbols RESULT_VARIABLE status)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "${NM} failed on ${PROGRAM}: ${status}")
endif()
# The list is really the program's: it writes files and so refers to write.
if(NOT symbols MATCHES "[ \t]write(@|\n)")
  message(FATAL_ERROR "no dynamic symbols read from ${PROGRAM}")
endif()
if(symbols MATCHES
   "[ \t](_*v?fork|_Fork|forkpty|daemon|posix_spawnp?|popen|system|wordexp|_*clone3?)(@|\n)")
  message(FATAL_ERROR "${PROGRAM} refers to ${CMAKE_MATCH_1}: a child could "
    "hold its lines after its death (D-354)")
endif()
file(GLOB_RECURSE sources
  "${SOURCE_DIR}/libs/*.cpp" "${SOURCE_DIR}/libs/*.h"
  "${SOURCE_DIR}/services/scada-io/*.cpp")
list(FILTER sources EXCLUDE REGEX "/tests/")
if(sources STREQUAL "")
  message(FATAL_ERROR "no sources found under ${SOURCE_DIR}")
endif()
foreach(source IN LISTS sources)
  file(READ "${source}" text)
  if(text MATCHES "(SYS_|__NR_)(clone3?|v?fork)")
    message(FATAL_ERROR "${source} names ${CMAKE_MATCH_0} (D-354)")
  endif()
endforeach()
