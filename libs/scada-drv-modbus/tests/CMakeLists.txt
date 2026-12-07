scada_add_test(scada-drv-modbus-unit-test KIND unit
  SOURCES
    addresses_test.cpp
    configure_test.cpp
    corpus_test.cpp
    frame_test.cpp
    golden_test.cpp
    protocol_test.cpp
  DEPENDS scada::drv-modbus scada::driver scada::conf)
# The framework's compile fixture (`compile_fixture.h`) reads YAML into an
# expanded file.
target_include_directories(scada-drv-modbus-unit-test PRIVATE
  ${PROJECT_SOURCE_DIR}/libs/scada-driver/tests)
target_compile_definitions(scada-drv-modbus-unit-test PRIVATE
  "SCADA_CONF_CORPUS_DIR=\"${PROJECT_SOURCE_DIR}/libs/scada-conf/tests/corpus\"")
target_compile_definitions(scada-drv-modbus-unit-test PRIVATE
  "SCADA_DRIVER_VECTORS=\"${PROJECT_SOURCE_DIR}/libs/scada-driver/tests/golden/driver-vectors.txt\"")
