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
#include "scada/driver/hal.h"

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
    NO_CDEV,  // GPIO without the character device: no chip has its `dev`
    // Some chips have their `dev` and some not: a chip being registered
    // lacks it for a moment, so this may pass at a retry (#675)
    SOME_WITHOUT_CDEV
};

// The bus of a chip (DI 13.1, `scan: auto`; D-407): PLATFORM when every
// device above it is on the platform bus (memory-mapped, the scan thread);
// I2C, SPI, USB or OTHER for the first that is on another bus (a helper
// thread); UNKNOWN when it could not be read (a helper thread too). Never
// NONE.
using Bus = driver::PlacementBus;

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

    // Main thread. The bus the chip `name` sits on (DI 13.1; D-407).
    // `read` is false when a read of the system file system failed, so that
    // UNKNOWN may change at a retry; true when what was read names no bus
    // (#675: only that UNKNOWN refuses a channel for good).
    [[nodiscard]] virtual Bus bus(std::string_view name,
                                  bool& read) const noexcept = 0;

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

// Main thread. The bus the chip `name` (`gpiochipN`) sits on, read from
// the system file system mounted at `sysfs_root` ("/sys" for the kernel's
// own; a test gives a tree of its own): its device, the link
// `<root>/bus/gpio/devices/<name>`, then each device above it up to
// `<root>/devices`. At the first one whose `subsystem` is not `platform`:
// I2C for `i2c`, SPI for `spi` or the class `spi_master`, USB for `usb`,
// OTHER for any other (DI 13.1: an expander, or a multi-function device on
// such a bus). PLATFORM if every one that has a bus is on the platform bus,
// and one has. UNKNOWN if the name is not a chip's, the link cannot be
// followed, or no device above has a bus. Allocates; never throws.
// `read` is false where a read failed (the link cannot be followed, the
// memory ran out), true where the tree was read and names no bus, or the
// name is not a chip's (#675).
[[nodiscard]] Bus chip_bus(std::string_view sysfs_root, std::string_view name,
                           bool& read) noexcept;
// As above, without telling a failed read from a tree that names no bus.
[[nodiscard]] Bus chip_bus(std::string_view sysfs_root,
                           std::string_view name) noexcept;

// The kernel itself: the character devices of the device directory, the
// `gpio` bus of the system file system. One object for the process.
[[nodiscard]] const Kernel& system_kernel() noexcept;

}  // namespace scada::io::gpio

#endif  // SCADA_IO_GPIO_V2

#endif  // SCADA_IO_GPIO_KERNEL_H
