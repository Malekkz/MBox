# Installed in libexec: the validation child (configuration schemas 13.1;
# D-205), and the boot oneshots `--recover` and `--observe` that its units
# run (13; D-215).
scada_add_executable(scada-conf SOURCES src/main.cpp
  DEPENDS scada::conf scada::confctl scada::common
  DESTINATION "${SCADA_INSTALL_LIBEXECDIR}")

# The units of the boot oneshots (configuration schemas 13; D-219), and the
# tree `--recover` commits at a unit's first start (13.5).
# Generated, as the services' units are, so that ExecStart names the
# executable where this tree installs it.
set(SCADA_CONF_EXECUTABLE "/${SCADA_INSTALL_LIBEXECDIR}/scada-conf")
foreach(oneshot IN ITEMS recover observe)
  set(unit "${CMAKE_CURRENT_BINARY_DIR}/scada-conf-${oneshot}.service")
  configure_file(
    "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-conf-${oneshot}.service.in"
    "${unit}" @ONLY)
  install(FILES "${unit}" DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}")
endforeach()
# The preset that enables both oneshots (D-219).
install(FILES "${PROJECT_SOURCE_DIR}/deploy/systemd/50-scada.preset"
  DESTINATION "${SCADA_INSTALL_SYSTEMD_PRESETDIR}")
install(FILES "${PROJECT_SOURCE_DIR}/deploy/initial-tree/system.yaml"
  DESTINATION "${SCADA_INSTALL_INITIAL_TREEDIR}")
# For the install tests, which verify these units with the services'.
set_property(GLOBAL APPEND PROPERTY SCADA_ONESHOT_UNITS
  scada-conf-recover.service scada-conf-observe.service)
