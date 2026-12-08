# Parts of the staged tree that belong to no single component.

install(FILES sysusers.d/scada.conf sysusers.d/scada-check.conf
  sysusers.d/scada-processes.conf
  DESTINATION "${SCADA_INSTALL_SYSUSERSDIR}")
# One malloc arena for every driver (D-263, #329): a drop-in that systemd
# applies to each unit named scada-drv-<protocol>.service.
install(FILES systemd/scada-drv-.service.d/environment.conf
  DESTINATION "${SCADA_INSTALL_SYSTEMD_UNITDIR}/scada-drv-.service.d")
# /run/scada, made at every boot (configuration schemas 13.2), for the
# host lock of the configuration checks (13.1) among others.
install(FILES tmpfiles.d/scada.conf DESTINATION "${SCADA_INSTALL_TMPFILESDIR}")

# The directories of reference 4.4 that are on disk. They are installed empty
# and owned by root; each is handed to its service's user by the issue that
# adds the service. /run/scada and /dev/shm/scada are on memory-backed
# filesystems and do not exist in the tree: /dev/shm/scada is created at boot
# from tmpfiles.d/scada-tagd.conf, installed with scada-tagd; /run/scada
# from tmpfiles.d/scada.conf, below.
install(DIRECTORY DESTINATION "${SCADA_INSTALL_CONFDIR}")
install(DIRECTORY DESTINATION "${SCADA_INSTALL_LIBEXECDIR}")
install(DIRECTORY DESTINATION "${SCADA_INSTALL_WEBDIR}")
foreach(subdir IN LISTS SCADA_INSTALL_STATE_SUBDIRS)
  install(DIRECTORY DESTINATION "${SCADA_INSTALL_STATEDIR}/${subdir}")
endforeach()
