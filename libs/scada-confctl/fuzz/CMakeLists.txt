# The line differences of `scadactl config diff` over two inputs of any
# bytes, as a staged file may hold (D-299); its seeds are pairs of trees'
# files, line ends, controls and broken UTF-8.
scada_add_fuzz_target(config_diff_fuzz
  SOURCES config_diff_fuzz.cpp
  DEPENDS scada::confctl)
