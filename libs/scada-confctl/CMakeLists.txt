# The work of `scadactl config ...` (configuration schemas 13; decision
# D-208): staging, validation with stage 7, and the commit. Linked by
# scadactl, and by scada-conf for 102e's automatic commits; never by a
# driver or scada-tagd (the link checks in the top-level CMakeLists.txt).
scada_add_library(scada-confctl
  SOURCES
    src/caller.cpp
    src/commands.cpp
    src/commit.cpp
    src/context.cpp
    src/diff.cpp
    src/flows.cpp
    src/history.cpp
    src/interrupt.cpp
    src/line_diff.cpp
    src/locks.cpp
    src/output.cpp
    src/prompt.cpp
    src/rollback.cpp
    src/boot.cpp
  DEPENDS scada::conf scada::confcommit scada::confcommit-tag scada::confchild
    scada::confstore)

# The install tree's paths at run time (reference 4.4): the destinations of
# ScadaInstall.cmake with a leading `/`.
target_compile_definitions(libscada-confctl PRIVATE
  "SCADA_CONFCTL_LIBEXEC_DIR=\"/${SCADA_INSTALL_LIBEXECDIR}\""
  "SCADA_CONFCTL_BIN_DIR=\"/${SCADA_INSTALL_BINDIR}\""
  "SCADA_CONFCTL_INITIAL_TREE_DIR=\"/${SCADA_INSTALL_INITIAL_TREEDIR}\"")

if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(fuzz)
endif()
