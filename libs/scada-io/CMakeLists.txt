# libscada-io: the I/O HAL of scada-io (driver interface contract 13;
# configuration schemas contract annex B; #107, D-305). The only place of
# the code that knows a backend.
scada_add_library(scada-io
  SOURCES
    src/describe.cpp
    src/io_hal.cpp
    src/process.cpp
    src/profile.cpp
    src/run.cpp
    src/sim_command.cpp
    src/sim_state.cpp
    src/sim_tool.cpp
  DEPENDS scada::driver scada::conf scada::common)

# B.3 promises the same bits for `ramp` and `random` on every platform
# (0.26.1): no multiply and add fused into one rounding, whatever the
# compiler's default contraction (D-307).
set_source_files_properties(src/profile.cpp PROPERTIES
  COMPILE_OPTIONS "-ffp-contract=off")

if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(fuzz)
endif()
