# The simulator parses what a driver sends and what a test commands
# (CLAUDE.md: every parser of outside input ships with a fuzz target).
scada_add_fuzz_target(request_fuzz
  SOURCES request_fuzz.cpp
  DEPENDS scada::modbus-sim)
