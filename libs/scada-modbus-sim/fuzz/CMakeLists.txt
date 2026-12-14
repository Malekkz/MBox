# The simulator parses what a driver sends and what a test commands
# (CLAUDE.md: every parser of outside input ships with a fuzz target).
scada_add_fuzz_target(request_fuzz
  SOURCES request_fuzz.cpp
  DEPENDS scada::modbus-sim)
# The RTU request parse (D-288): what a driver sends on a line.
scada_add_fuzz_target(rtu_request_fuzz
  SOURCES rtu_request_fuzz.cpp
  DEPENDS scada::modbus-sim)
