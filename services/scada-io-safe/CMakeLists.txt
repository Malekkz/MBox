# scada-io-safe: scada-io's stop step (driver interface contract 13.4; #107,
# D-354): a thin main over libscada-io and libscada-driver. Installed with
# scada-io and its unit (#107 107-e2, D-414), among the programs a unit runs
# and no user does (reference 4.4): the unit's ExecStopPost=.
scada_add_executable(scada-io-safe SOURCES src/main.cpp DEPENDS scada::io
  DESTINATION "${SCADA_INSTALL_LIBEXECDIR}")
