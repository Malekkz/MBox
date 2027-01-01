# The `io` keys' compile over expanded files (configuration schemas
# contract annex B; driver interface conformance test 33; #107): a
# configuration is outside input.
scada_add_fuzz_target(io_describe_fuzz
  SOURCES describe_fuzz.cpp
  DICTIONARY io_describe_fuzz.dict
  DEPENDS scada::io scada::driver scada::conf)

# The control tool's commands (driver interface contract 14; D-307): text a
# test or a person types.
scada_add_fuzz_target(io_sim_command_fuzz
  SOURCES sim_command_fuzz.cpp
  DEPENDS scada::io)

# The simulator state's header (driver interface contract 14; D-307): another
# process writes the file.
scada_add_fuzz_target(io_sim_header_fuzz
  SOURCES sim_header_fuzz.cpp
  DEPENDS scada::io)

# The `iio` backend's parse of a `_raw` attribute (driver interface contract
# 13; #107 slice 107-h1, D-403): the kernel's driver writes the text.
scada_add_fuzz_target(io_iio_raw_fuzz
  SOURCES iio_raw_fuzz.cpp
  DEPENDS scada::io)
