# The kernel's interface headers are a section of the licence report of
# their own, and are no component of the bill of materials (D-345).
include("${CMAKE_CURRENT_LIST_DIR}/check_helpers.cmake")

file(READ "${REPORT_DIR}/licence-report.md" report)
expect_contains("${report}" "## System interfaces")
expect_contains("${report}"
  "| `linux/gpio.h` | GPL-2.0 WITH Linux-syscall-note | The GPIO character device |")
expect_contains("${report}"
  "| `linux/can/raw.h` | GPL-2.0 WITH Linux-syscall-note | A header in a subdirectory |")
expect_contains("${report}" "No third-party dependencies.")

file(READ "${REPORT_DIR}/sbom.cdx.json" sbom)
string(JSON count LENGTH "${sbom}" components)
if(NOT count EQUAL 0)
  message(FATAL_ERROR "Expected no components, got ${count}.")
endif()
