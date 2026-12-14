# The Modbus simulator (TCP and RTU; D-243, D-288) is a test tool, not part
# of the product image: it is installed only with the component
# `test-tools` (decision D-41):
#   cmake --install build/dev --component test-tools --prefix <directory>
add_executable(scada-modbus-sim src/main.cpp)
target_link_libraries(scada-modbus-sim PRIVATE scada::modbus-sim)
scada_target_defaults(scada-modbus-sim)
install(TARGETS scada-modbus-sim
  RUNTIME DESTINATION "${SCADA_INSTALL_BINDIR}"
  COMPONENT test-tools
  EXCLUDE_FROM_ALL)
