# Installed in libexec: the validation child (configuration schemas 13.1;
# D-205), and the boot oneshots `--recover` and `--observe` that its units
# run (13; D-215).
scada_add_executable(scada-conf SOURCES src/main.cpp
  DEPENDS scada::conf scada::confctl scada::common
  DESTINATION "${SCADA_INSTALL_LIBEXECDIR}")

# The units of the boot oneshots (configuration schemas 13; D-219), and the
# tree `--recover` commits at a unit's first start (13.5).
install(FILES
  "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-conf-recover.service"
  "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-conf-observe.service"
  DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}")
install(FILES "${PROJECT_SOURCE_DIR}/deploy/initial-tree/system.yaml"
  DESTINATION "${SCADA_INSTALL_INITIAL_TREEDIR}")
# For the install tests, which verify these units with the services'.
set_property(GLOBAL APPEND PROPERTY SCADA_ONESHOT_UNITS
  scada-conf-recover.service scada-conf-observe.service)
