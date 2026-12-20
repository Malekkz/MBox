# Installs only the component `test-tools` of BUILD_DIR into a fresh tree at
# STAGE and checks that it holds the test tools, exactly, and nothing of the
# product image: the simulator writer, the Modbus simulator and the scada-io
# simulator's control tool (D-41, D-243, D-307).

file(REMOVE_RECURSE "${STAGE}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${BUILD_DIR}" --prefix "${STAGE}"
    --component test-tools
  RESULT_VARIABLE result)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "cmake --install --component test-tools failed: ${result}")
endif()
set(expected
  "${BINDIR}/scada-io-sim;${BINDIR}/scada-modbus-sim;${BINDIR}/scada-sim")
foreach(file IN LISTS expected)
  if(NOT EXISTS "${STAGE}/${file}")
    message(SEND_ERROR "missing file: ${file}")
  endif()
endforeach()
file(GLOB_RECURSE installed RELATIVE "${STAGE}" "${STAGE}/*")
list(SORT installed)
if(NOT installed STREQUAL expected)
  message(SEND_ERROR
    "the component holds other files than the test tools: ${installed}")
endif()
