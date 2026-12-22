# Runs scada_test_timeout (ScadaTestTimeout.cmake) with KIND and TIMEOUT and
# prints "limit <seconds>"; a refusal ends the script with its error.
include("${MODULE_DIR}/ScadaTestTimeout.cmake")
scada_test_timeout("${KIND}" "${TIMEOUT}" limit)
message("limit ${limit}")
