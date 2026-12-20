# The control tool of the scada-io simulator (driver interface contract 14;
# D-307) is a test tool, not part of the product image: it is installed only
# with the component `test-tools` (decision D-41):
#   cmake --install build/dev --component test-tools --prefix <directory>
add_executable(scada-io-sim src/main.cpp)
target_link_libraries(scada-io-sim PRIVATE scada::io)
scada_target_defaults(scada-io-sim)
install(TARGETS scada-io-sim
  RUNTIME DESTINATION "${SCADA_INSTALL_BINDIR}"
  COMPONENT test-tools
  EXCLUDE_FROM_ALL)
