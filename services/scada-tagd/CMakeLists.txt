scada_add_executable(scada-tagd SOURCES src/main.cpp DEPENDS scada::tagd)
# The unit names the version store (configuration schemas 13.5, D-227):
# scada-tagd follows its `active` version; --tag-set is for hand use and tests.
scada_install_service(scada-tagd
  DESCRIPTION "MBox tag database daemon"
  WATCHDOG_SEC 10
  ARGUMENTS --store /var/lib/scada/conf)

# The platform creates the base directory of the tag database at boot (tag
# database contract, section 3.1); scada-tagd does not.
install(FILES "${PROJECT_SOURCE_DIR}/deploy/tmpfiles.d/scada-tagd.conf"
  DESTINATION "${SCADA_INSTALL_TMPFILESDIR}")

# Section 12: scada-tagd writes the retained values, in a file system the
# unit makes read-only otherwise.
install(FILES "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-tagd.service.d/retain.conf"
  DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-tagd.service.d")

# Configuration schemas 13.5: scada-tagd writes /run/scada/tagd/refused.json,
# in a file system the unit makes read-only otherwise (D-227).
install(FILES "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-tagd.service.d/refused.conf"
  DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-tagd.service.d")

# Decision D-59: the stop of scada-tagd is bounded (5 s for the retain
# writer, then an exit at once); systemd waits 15 s for it.
install(FILES "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-tagd.service.d/stop.conf"
  DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-tagd.service.d")

# Decision D-171: the start of scada-tagd may wait 30 s for the clock; systemd
# waits 90 s for it.
install(FILES "${PROJECT_SOURCE_DIR}/deploy/systemd/scada-tagd.service.d/start.conf"
  DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-tagd.service.d")
