# The `io` keys' compile over expanded files (configuration schemas
# contract annex B; driver interface conformance test 33; #107): a
# configuration is outside input.
scada_add_fuzz_target(io_describe_fuzz
  SOURCES describe_fuzz.cpp
  DICTIONARY io_describe_fuzz.dict
  DEPENDS scada::io scada::driver scada::conf)
