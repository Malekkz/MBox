# Installed in libexec: in this slice only scada-conf itself runs it, as the
# validation child (configuration schemas 13.1; decision D-205).
scada_add_executable(scada-conf SOURCES src/main.cpp DEPENDS scada::conf
  DESTINATION "${SCADA_INSTALL_LIBEXECDIR}")
