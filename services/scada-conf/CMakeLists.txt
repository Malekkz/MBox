# Installed in libexec: the validation child (configuration schemas 13.1;
# D-205), and the boot oneshots `--recover` and `--observe` that its units
# run (13; D-215).
scada_add_executable(scada-conf SOURCES src/main.cpp
  DEPENDS scada::conf scada::confctl scada::common
  DESTINATION "${SCADA_INSTALL_LIBEXECDIR}")
