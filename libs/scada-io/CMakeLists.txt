# libscada-io: the I/O HAL of scada-io (driver interface contract 13;
# configuration schemas contract annex B; #107, D-305). The only place of
# the code that knows a backend.
scada_add_library(scada-io
  SOURCES
    src/debounce.cpp
    src/describe.cpp
    src/files_estimate.cpp
    src/gpio_backend.cpp
    src/gpio_kernel.cpp
    src/handover.cpp
    src/iio_backend.cpp
    src/iio_sysfs.cpp
    src/io_hal.cpp
    src/lock_watch.cpp
    src/open_level.cpp
    src/process.cpp
    src/profile.cpp
    src/run.cpp
    src/sim_command.cpp
    src/sim_state.cpp
    src/sim_tool.cpp
  DEPENDS scada::driver scada::conf scada::common)

# The `gpio` backend needs version 2 of the GPIO character device's
# interface in <linux/gpio.h> (Linux 5.10 or later; #107 slice 107-g,
# D-345). Without it, or with SCADA_IO_GPIO off, the backend is not built
# and a `gpio` channel is not run (DI 11.3), with the reason in its record.
# The header is a kernel interface under GPL-2.0 WITH Linux-syscall-note,
# listed in third-party/system-interfaces.json (D-345).
option(SCADA_IO_GPIO "Build the gpio backend of scada-io where the kernel headers have it" ON)
if(SCADA_IO_GPIO)
  include(CheckCXXSourceCompiles)
  check_cxx_source_compiles([=[
#include <linux/gpio.h>
int main() {
  gpio_v2_line_request request{};
  gpio_v2_line_values values{};
  (void)request;
  (void)values;
  return GPIO_V2_GET_LINE_IOCTL == GPIO_V2_LINE_GET_VALUES_IOCTL ? 1 : 0;
}
]=] SCADA_IO_HAVE_GPIO_V2)
endif()
if(SCADA_IO_GPIO AND SCADA_IO_HAVE_GPIO_V2)
  set(scada_io_gpio_built ON)
  target_compile_definitions(libscada-io PUBLIC SCADA_IO_GPIO_V2=1)
else()
  set(scada_io_gpio_built OFF)
  target_compile_definitions(libscada-io PUBLIC SCADA_IO_GPIO_V2=0)
endif()

# B.3 promises the same bits for `ramp` and `random` on every platform
# (0.26.1): no multiply and add fused into one rounding, whatever the
# compiler's default contraction (D-307).
set_source_files_properties(src/profile.cpp PROPERTIES
  COMPILE_OPTIONS "-ffp-contract=off")

if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(fuzz)
endif()

# The descriptor limit the units of this build install (LimitNOFILE,
# cmake/ScadaUnitLimits.cmake; #107 107-e2b, D-414): from the same variable
# that renders the unit and writes unit-limits.json, never a second literal.
# The check mode compares a tree's estimate with it (CW-1015).
target_compile_definitions(libscada-io PUBLIC
  SCADA_IO_UNIT_FILES_LIMIT=${SCADA_UNIT_LIMIT_NOFILE}
  "SCADA_IO_UNIT_FILES_LIMIT_TEXT=\"${SCADA_UNIT_LIMIT_NOFILE}\"")
