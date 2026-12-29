#ifndef SCADA_IO_GPIO_KERNEL_H
#define SCADA_IO_GPIO_KERNEL_H

// The kernel's GPIO character device, version 2 of its interface, as the
// `gpio` backend of the I/O HAL uses it (driver interface contract 13;
// #107 slice 107-g, D-345). The backend reaches the kernel only through
// this class, so that its tests can give it a chip that is not there (this
// container and the test runners have none). `system_gpio_kernel()` is the
// kernel itself.
//
// Only in a build whose <linux/gpio.h> has version 2 (Linux 5.10 or later):
// SCADA_IO_GPIO_V2 is 1. In any other build a `gpio` channel is not run
// (DI 11.3), and this header declares nothing.

#if SCADA_IO_GPIO_V2

#include "scada/common/realtime.h"

#include <linux/gpio.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace scada::io::gpio {

// What the kernel offers (D-345, the probe at open).
enum class Support : std::uint8_t {
    OK = 1,   // GPIO and its character device
    NO_GPIO,  // no GPIO at all (no `gpio` bus)
    NO_CDEV   // GPIO without the character device
};

// The bus of a chip and of every device above it (DI 13.1, `scan: auto`).
enum class Placement : std::uint8_t {
    PLATFORM = 1,  // all on the platform bus: memory-mapped, the scan thread
    OTHER,         // some other bus (I2C, SPI, USB): a helper thread
    UNKNOWN        // could not be read: treated as OTHER
};

// Every call returns 0 or an errno value; none throws.
class Kernel {
public:
    Kernel() = default;
    virtual ~Kernel() = default;
    Kernel(const Kernel&) = delete;
    Kernel& operator=(const Kernel&) = delete;
    Kernel(Kernel&&) = delete;
    Kernel& operator=(Kernel&&) = delete;

    // Main thread, outside the cycle. Whether the kernel has GPIO and its
    // character device.
    [[nodiscard]] virtual Support support() const noexcept = 0;

    // Main thread. The kernel's names of the chips' character devices
    // (`gpiochipN`), in any order. Allocates.
    [[nodiscard]] virtual int chips(
        std::vector<std::string>& names) const noexcept = 0;

    // Main thread. Opens the chip `name` (one of `chips`), read-only and
    // close-on-exec, into `chip`.
    [[nodiscard]] virtual int open_chip(std::string_view name,
                                        int& chip) const noexcept = 0;

    // Main thread. GPIO_GET_CHIPINFO_IOCTL.
    [[nodiscard]] virtual int chip_info(int chip,
                                        gpiochip_info& info) const noexcept = 0;

    // Main thread. GPIO_V2_GET_LINEINFO_IOCTL for `info.offset`.
    [[nodiscard]] virtual int line_info(
        int chip, gpio_v2_line_info& info) const noexcept = 0;

    // Main thread. GPIO_V2_GET_LINE_IOCTL: on 0, `request.fd` holds the
    // lines until it is closed.
    [[nodiscard]] virtual int request_lines(
        int chip, gpio_v2_line_request& request) const noexcept = 0;

    // Main thread. GPIO_V2_LINE_SET_CONFIG_IOCTL on a line request: the
    // configuration of every line of it, in place, no line released. Always
    // the whole configuration: Linux 5.10 and 6.1 apply the flags even of a
    // line given no direction (D-411).
    [[nodiscard]] virtual int set_config(
        int request, gpio_v2_line_config& config) const noexcept = 0;

    // Main thread. Where the chip `name` sits (DI 13.1).
    [[nodiscard]] virtual Placement placement(
        std::string_view name) const noexcept = 0;

    // Main thread. Closes a chip or a line request; the lines of a request
    // are released.
    virtual void close(int descriptor) const noexcept = 0;

    // Scan thread. GPIO_V2_LINE_GET_VALUES_IOCTL on a line request: one
    // non-blocking system call (DI 13.3), no allocation.
    SCADA_RT [[nodiscard]] virtual int get_values(
        int request, gpio_v2_line_values& values) const noexcept = 0;

    // Scan thread. GPIO_V2_LINE_SET_VALUES_IOCTL on a line request, as
    // get_values. 0 says that the kernel took the values, not that the line
    // has them: a kernel whose controller drivers return nothing from a
    // write (6.12 and before; some drivers at 6.15) answers 0 for a write
    // its controller refused (D-411).
    SCADA_RT [[nodiscard]] virtual int set_values(
        int request, gpio_v2_line_values& values) const noexcept = 0;
};

// The kernel itself: the character devices of the device directory, the
// `gpio` bus of the system file system. One object for the process.
[[nodiscard]] const Kernel& system_kernel() noexcept;

}  // namespace scada::io::gpio

#endif  // SCADA_IO_GPIO_V2

#endif  // SCADA_IO_GPIO_KERNEL_H
